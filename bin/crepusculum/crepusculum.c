#include <crepusculum_protocol.h>
#include <math.h>
#include <realm.h>
#include <spawn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <time.h>
#include <vbus.h>
#include <vespera/dev/ioctl_framebuffer.h>
#include <vespera/dev/mice.h>
#include <vespera/fcntl.h>
#include <vespera/handles.h>
#include <chronos.h>

#include <wayland-server.h>
#include <wayland-server-protocol.h>
#include <wayland-protocols/xdg-shell-server-protocol.h>
#include <wayland-protocols/wlr-layer-shell-unstable-v1-server-protocol.h>

#include <unit.h>

#include "crepusculum.h"
#include "crepusculum_xdg_shell.h"
#include "crepusculum_wayland.h"
#include "crepusculum_layer_shell.h"
#include "crepusculum_foreign_toplevel.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
#include "luautil.h"
#include "monteserrat_12.c"
#include "poll.h"
#include "unistd.h"
#include "window_close_symbolic_16px.h"
#include "window_maximize_symbolic_16px.h"
#include "window_minimize_symbolic_16px.h"
#include "xcursor_loader.h"
#include "fcntl.h"
#include <vespera/dev/kbd.h>

#define WAYLAND_SOCKET_PATH "/tmp/wayland-0"

#define KBD_BUF_SIZE 64

#define MICE_BTN_LEFT   (1u << 0)
#define MICE_BTN_RIGHT  (1u << 1)
#define MICE_BTN_MIDDLE (1u << 2)

/* --- Constants & Macros --------------------------------------------------- */

#define MOUSE_BUF_SIZE 256  /* must be power of two */

// Typography
#define FONT_LINE_HEIGHT 15
#define FONT_BASE_LINE 3

// Fallbacks
#define FALLBACK_XCURSOR_PATH "/usr/share/icons/Bibata-Modern-Ice/cursors/left_ptr"
#define FALLBACK_DESKTOP_BIN "/bin/firmament"

// Mouse Buttons
#define BTN_CLOSE_IDX 0
#define BTN_MAXIMIZE_IDX 1
#define BTN_MINIMIZE_IDX 2
#define BTN_NONE_IDX (-1)

/* Resize handle geometry */
#define RESIZE_ZONE    6   /* px vom Rand (innen) = Resize-Trefferzone */
#define RESIZE_CORNER  20  /* px von der Ecke für diagonalen Handle  */
#define MIN_CONTENT_W  160 /* minimale Content-Breite beim Resize     */
#define MIN_CONTENT_H  80  /* minimale Content-Höhe beim Resize       */

static const uint8_t G_CURSOR_MAP[16][16] = {
    {2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 0, 0, 0, 0, 0},
    {2, 1, 1, 1, 2, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 1, 1, 2, 2, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0},
    {2, 2, 2, 0, 0, 2, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 2, 1, 1, 2, 0, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 2, 1, 1, 2, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 2, 1, 1, 2, 0, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 0, 2, 2, 2, 0, 0, 0, 0, 0, 0}
};

static uint32_t g_cursor_pixels[16 * 16];


/* Forward declarations */
static void dirty_expand(int32_t x0, int32_t y0, int32_t x1, int32_t y1);
static void window_focus_next(void);

static RealmID realm_id = 0;
compositor_state_t g_comp;
static loaded_cursor_t g_xcursor;
static bool g_xcursor_ok = false;

/* --- Color Helpers -------------------------------------------------------- */
static uint8_t color_get_a(uint32_t c) {
    return (c >> 24) & 0xFF;
}

static uint8_t color_get_r(uint32_t c) {
    return (c >> 16) & 0xFF;
}

static uint8_t color_get_g(uint32_t c) {
    return (c >> 8) & 0xFF;
}

static uint8_t color_get_b(uint32_t c) {
    return c & 0xFF;
}

static uint32_t color_make(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static uint32_t color_blend(uint32_t fg, uint32_t bg, uint8_t alpha) {
    if (alpha == 255) return fg;
    if (alpha == 0) return bg;
    uint32_t inv_alpha = 255 - alpha;
    uint8_t r = (color_get_r(fg) * alpha + color_get_r(bg) * inv_alpha) / 255;
    uint8_t g = (color_get_g(fg) * alpha + color_get_g(bg) * inv_alpha) / 255;
    uint8_t b = (color_get_b(fg) * alpha + color_get_b(bg) * inv_alpha) / 255;
    return color_make(255, r, g, b);
}

/* Premultiplied ARGB8888 src-over blend (Wayland buffer convention). */
static inline uint32_t color_blend_premul(uint32_t fg, uint32_t bg) {
    const uint32_t a = fg >> 24;
    if (a == 255u) return fg;
    if (a == 0u) return bg;
    const uint32_t inv_a = 255u - a;
    uint32_t r = ((fg >> 16) & 0xFFu) + ((((bg >> 16) & 0xFFu) * inv_a + 127u) / 255u);
    uint32_t g = ((fg >> 8)  & 0xFFu) + ((((bg >> 8)  & 0xFFu) * inv_a + 127u) / 255u);
    uint32_t b = ( fg        & 0xFFu) + ((( bg        & 0xFFu) * inv_a + 127u) / 255u);
    if (r > 255u) r = 255u;
    if (g > 255u) g = 255u;
    if (b > 255u) b = 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static inline bool window_is_transparent(const crep_window_t* w) {
    return w && w->is_layer_surface && w->has_alpha;
}

bool window_has_ssd(const crep_window_t* w) {
    return w && !w->fullscreen && !w->is_layer_surface;
}

crep_layer_t window_effective_layer(const crep_window_t* w) {
    if (!w) return CREP_LAYER_NORMAL;
    if (w->is_layer_surface) {
        switch (w->layer_current.layer) {
            case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND: return CREP_LAYER_BACKGROUND;
            case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:     return CREP_LAYER_BOTTOM;
            case ZWLR_LAYER_SHELL_V1_LAYER_TOP:        return CREP_LAYER_TOP;
            case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:    return CREP_LAYER_OVERLAY;
            default:                                   return CREP_LAYER_TOP;
        }
    }
    if (w->fullscreen) return CREP_LAYER_FULLSCREEN;
    if (w->flags & VBUS_DISP_FLAG_TOPMOST) return CREP_LAYER_TOP;
    return CREP_LAYER_NORMAL;
}

bool window_point_in_input_region(const crep_window_t* w, int32_t x, int32_t y) {
    if (!w) return false;
    if (!w->input_region.has_region) return true;
    if (w->input_region.empty) return false;
    const int32_t lx = x - (int32_t)(w->x + w->content_x);
    const int32_t ly = y - (int32_t)(w->y + w->content_y);
    return lx >= w->input_region.x0 && lx < w->input_region.x1 &&
           ly >= w->input_region.y0 && ly < w->input_region.y1;
}

static uint32_t color_lighten(uint32_t c, uint8_t amount) {
    uint8_t r = color_get_r(c);
    uint8_t g = color_get_g(c);
    uint8_t b = color_get_b(c);
    r += (uint8_t)((255 - r) * amount / 255);
    g += (uint8_t)((255 - g) * amount / 255);
    b += (uint8_t)((255 - b) * amount / 255);
    return color_make(color_get_a(c), r, g, b);
}

static uint32_t color_darken(uint32_t c, uint8_t amount) {
    uint8_t r = (uint8_t)(color_get_r(c) * (255u - amount) / 255u);
    uint8_t g = (uint8_t)(color_get_g(c) * (255u - amount) / 255u);
    uint8_t b = (uint8_t)(color_get_b(c) * (255u - amount) / 255u);
    return color_make(color_get_a(c), r, g, b);
}

static inline void fill_u32(uint32_t* restrict dst, uint32_t val, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) dst[i] = val;
}

/* --- Initialization & Basics ---------------------------------------------- */
static void init_cursor_pixels(void) {
    for (int row = 0; row < 16; row++) {
        for (int col = 0; col < 16; col++) {
            switch (G_CURSOR_MAP[row][col]) {
                case 1:
                    g_cursor_pixels[row * 16 + col] = 0xFFFFFFFF;
                    break;
                case 2:
                    g_cursor_pixels[row * 16 + col] = 0xFF000000;
                    break;
                default:
                    g_cursor_pixels[row * 16 + col] = 0x00000000;
                    break;
            }
        }
    }

    g_xcursor_ok = xcursor_load_file(
        g_comp.display_cfg.cursor_xcursor_path, g_comp.display_cfg.cursor_xcursor_target_size, &g_xcursor
    );

    if (g_xcursor_ok) {
        printf(
            "Crepusculum: cursor loaded from '%s' (%ux%u)\n", FALLBACK_XCURSOR_PATH, g_xcursor.width, g_xcursor.height
        );
    } else {
        printf("Crepusculum: xcursor load failed, using built-in fallback\n");
    }
}

static void init_hw_cursor(void) {
    fb_cursor_image_t img;
    if (g_xcursor_ok) {
        img.pixels = g_xcursor.pixels;
        img.width = g_xcursor.width;
        img.height = g_xcursor.height;
        img.hotspot_x = (int32_t)g_xcursor.xhot;
        img.hotspot_y = (int32_t)g_xcursor.yhot;
    } else {
        img.pixels = g_cursor_pixels;
        img.width = 16;
        img.height = 16;
        img.hotspot_x = 0;
        img.hotspot_y = 0;
    }

    if (ioctl(g_comp.fb, FB_IOCTL_CURSOR_SET_IMAGE, &img) == 0) {
        fb_cursor_pos_t pos = {.x = g_comp.mx, .y = g_comp.my};
        uint32_t vis = 1;
        ioctl(g_comp.fb, FB_IOCTL_CURSOR_MOVE, &pos);
        ioctl(g_comp.fb, FB_IOCTL_CURSOR_VISIBLE, &vis);
        g_comp.hw_cursor = true;
        printf("Crepusculum: hardware cursor enabled (%ux%u)\n", img.width, img.height);
    } else {
        g_comp.hw_cursor = false;
        printf("Crepusculum: hardware cursor unavailable, using software cursor\n");
    }
}

static void crep_get_work_area(uint32_t* x, uint32_t* y, uint32_t* w, uint32_t* h) {
    *x = g_comp.struts.left;
    *y = g_comp.struts.top;
    *w = g_comp.info.width - g_comp.struts.left - g_comp.struts.right;
    *h = g_comp.info.height - g_comp.struts.top - g_comp.struts.bottom;
}

static crep_window_t* find_window_by_id(uint32_t id) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_comp.windows[i].active && g_comp.windows[i].id == id) return &g_comp.windows[i];
    }
    return NULL;
}

static crep_window_t* find_window_by_owner(uint32_t owner) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_comp.windows[i].active && g_comp.windows[i].owner_realm_id == owner) return &g_comp.windows[i];
    }
    return NULL;
}

crep_window_t* alloc_window_slot(void) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (!g_comp.windows[i].in_use) {
            memset(&g_comp.windows[i], 0, sizeof(g_comp.windows[i]));
            g_comp.windows[i].in_use = true;
            g_comp.windows[i].sync_shm = -1;
            g_comp.windows[i].fb_shm = -1;
            return &g_comp.windows[i];
        }
    }
    return NULL;
}

/* --- Z-Order Management --------------------------------------------------- */
inline int w_slot(const crep_window_t* w) {
    return (int)(w - g_comp.windows);
}

void z_add(int slot) {
    if (slot < 0 || slot >= MAX_WINDOWS || g_comp.z_count >= MAX_WINDOWS) return;
    for (int i = 0; i < g_comp.z_count; i++) {
        if (g_comp.z_order[i] == slot) return;
    }

    const crep_layer_t layer = window_effective_layer(&g_comp.windows[slot]);
    int insert_pos = g_comp.z_count;
    for (int i = 0; i < g_comp.z_count; i++) {
        if (window_effective_layer(&g_comp.windows[g_comp.z_order[i]]) > layer) {
            insert_pos = i;
            break;
        }
    }

    if (insert_pos < g_comp.z_count) {
        memmove(&g_comp.z_order[insert_pos + 1], &g_comp.z_order[insert_pos],
                (size_t)(g_comp.z_count - insert_pos) * sizeof(int));
    }
    g_comp.z_order[insert_pos] = slot;
    g_comp.z_count++;
}

void z_remove(int slot) {
    for (int i = 0; i < g_comp.z_count; i++) {
        if (g_comp.z_order[i] == slot) {
            memmove(&g_comp.z_order[i], &g_comp.z_order[i + 1], (size_t)(g_comp.z_count - i - 1) * sizeof(int));
            g_comp.z_count--;
            return;
        }
    }
}

void z_reposition(int slot) {
    z_remove(slot);
    z_add(slot);
}

static void z_raise(int slot) {
    crep_window_t* w = &g_comp.windows[slot];
    if (w->is_layer_surface) return;
    if (g_comp.desktop_spawned && w->owner_realm_id == g_comp.desktop_realm_id) return;

    int pos = -1;
    for (int i = 0; i < g_comp.z_count; i++) {
        if (g_comp.z_order[i] == slot) {
            pos = i;
            break;
        }
    }
    if (pos < 0) return;

    const crep_layer_t my_layer = window_effective_layer(w);
    int top = pos;
    while (top + 1 < g_comp.z_count &&
           window_effective_layer(&g_comp.windows[g_comp.z_order[top + 1]]) <= my_layer) {
        top++;
    }

    if (pos != top) {
        memmove(&g_comp.z_order[pos], &g_comp.z_order[pos + 1], (size_t)(top - pos) * sizeof(int));
        g_comp.z_order[top] = slot;
    }
}

/* --- SHM Buffers ---------------------------------------------------------- */
int window_alloc_shm(crep_window_t* w) {
    const uint32_t sync_size = sizeof(crep_sync_t);
    const uint32_t fb_size = w->content_w * w->content_h * CREP_BPP;

    w->sync_shm = shm_open(w->sync_shm_name, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (w->sync_shm == INVALID_HANDLE || ftruncate(w->sync_shm, sync_size) == INVALID_HANDLE) return -1;

    w->sync = (crep_sync_t*)mmap(NULL, sync_size, PROT_READ | PROT_WRITE, MAP_SHARED, w->sync_shm, 0);
    if (w->sync == MAP_FAILED) return -1;
    memset(w->sync, 0, sync_size);

    w->fb_shm = shm_open(w->fb_shm_name, O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (w->fb_shm == INVALID_HANDLE || ftruncate(w->fb_shm, fb_size) == INVALID_HANDLE) return -1;

    w->pixels = (uint32_t*)mmap(NULL, fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, w->fb_shm, 0);
    if (w->pixels == MAP_FAILED) return -1;

    w->mapped_fb_size = fb_size;
    w->pixels_w = w->content_w;
    w->pixels_h = w->content_h;

    for (uint32_t i = 0; i < w->content_w * w->content_h; i++) w->pixels[i] = g_comp.display_cfg.bg_color;

    w->sync->width = w->content_w;
    w->sync->height = w->content_h;
    w->sync->bpp = CREP_BPP;
    w->sync->pitch = w->content_w * CREP_BPP;
    w->sync->dirty = 0;
    w->sync->seq = 0;
    __atomic_store_n(&w->sync->magic, (uint32_t)CREP_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&w->sync->ready, 1u, __ATOMIC_RELEASE);

    return 0;
}

void window_free_shm(crep_window_t* w) {
    if (w->sync && w->sync != MAP_FAILED) munmap(w->sync, sizeof(crep_sync_t));
    if (w->pixels && w->pixels != (void*)MAP_FAILED && w->mapped_fb_size > 0) {
        munmap(w->pixels, w->mapped_fb_size);
    }
    if (w->sync_shm >= 0) {
        close(w->sync_shm);
        w->sync_shm = -1;
    }
    if (w->fb_shm >= 0) {
        close(w->fb_shm);
        w->fb_shm = -1;
    }
    shm_unlink(w->sync_shm_name);
    shm_unlink(w->fb_shm_name);
    w->sync = NULL;
    w->pixels = NULL;
    w->mapped_fb_size = 0;
    w->pixels_w = 0;
    w->pixels_h = 0;
}

int window_resize_shm(crep_window_t* w) {
    if (w->pixels && w->pixels != MAP_FAILED && w->mapped_fb_size > 0) {
        munmap(w->pixels, w->mapped_fb_size); /* alte, tatsächlich gemappte Größe */
        w->pixels = NULL;
        w->mapped_fb_size = 0;
        w->pixels_w = 0;
        w->pixels_h = 0;
    }

    const uint32_t new_fb_size = w->content_w * w->content_h * CREP_BPP;
    if (ftruncate(w->fb_shm, new_fb_size) < 0) return -1;

    w->pixels = (uint32_t*)mmap(NULL, new_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, w->fb_shm, 0);
    if (w->pixels == MAP_FAILED) return -1;

    w->mapped_fb_size = new_fb_size;
    w->pixels_w = w->content_w;
    w->pixels_h = w->content_h;

    w->sync->width = w->content_w;
    w->sync->height = w->content_h;
    w->sync->pitch = w->content_w * CREP_BPP;
    return 0;
}

static inline bool window_has_pixels(const crep_window_t* w) {
    return w->held_shm_buf != NULL ||
           (w->pixels != NULL && w->pixels != MAP_FAILED && w->mapped_fb_size > 0);
}

static inline const uint32_t* window_get_pixels(
    const crep_window_t* w, uint32_t* out_w, uint32_t* out_h, uint32_t* out_stride_px
) {
    if (w->held_shm_buf) {
        const int32_t bw = wl_shm_buffer_get_width(w->held_shm_buf);
        const int32_t bh = wl_shm_buffer_get_height(w->held_shm_buf);
        const int32_t stride_bytes = wl_shm_buffer_get_stride(w->held_shm_buf);
        if (bw <= 0 || bh <= 0 || stride_bytes <= 0) return NULL;
        *out_w = (uint32_t)bw;
        *out_h = (uint32_t)bh;
        *out_stride_px = (uint32_t)stride_bytes / 4u;
        return (const uint32_t*)wl_shm_buffer_get_data(w->held_shm_buf);
    }
    if (w->pixels && w->pixels != MAP_FAILED && w->pixels_w > 0 && w->pixels_h > 0) {
        *out_w = w->pixels_w;
        *out_h = w->pixels_h;
        *out_stride_px = w->pixels_w;
        return w->pixels;
    }
    return NULL;
}

/* --- Window Actions ------------------------------------------------------- */
static void window_focus_next(void);

/* Schickt xdg_toplevel.configure + xdg_surface.configure an einen Wayland-
 * Client, mit den aktuellen Content-Massen und dem aktuellen State-Set
 * (maximized/activated). Ein Configure ist nur ein VORSCHLAG -- der Client
 * antwortet mit ack_configure und committed danach einen Buffer in dieser
 * (oder einer eigenen) Groesse; wl_surface_iface_commit() passt das SHM-
 * Backing dann an, falls sie abweicht.
 *
 * content_w/content_h = 0 bedeutet "Client waehlt selbst". */
static void wayland_send_configure(crep_window_t* w, uint32_t content_w, uint32_t content_h) {
    if (!w || !w->is_wayland || !w->xdg_toplevel_res || !w->xdg_surface_res) return;

    /* Solange der Client noch keinen echten Buffer geliefert hat, sind
     * content_w/content_h bei normalen Floating-Fenstern nur Platzhalter (1x1) --
     * die duerfen NIE als Groessenvorschlag rausgehen, sonst schrumpft das Fenster
     * auf 1x1. Bei fullscreen/maximized sind dagegen bereits die echten Zielmasse
     * (Monitor- bzw. Work-Area-Groesse) gesetzt, die der Client im Configure
     * erhalten muss. */
    if (!w->has_buffer && !w->fullscreen && !w->maximized) {
        content_w = 0;
        content_h = 0;
    }
    w->last_cfg_w = content_w;
    w->last_cfg_h = content_h;

    struct wl_array states;
    wl_array_init(&states);

    if (w->fullscreen) {
        uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
        if (s) *s = XDG_TOPLEVEL_STATE_FULLSCREEN;
    } else if (w->maximized) {
        uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
        if (s) *s = XDG_TOPLEVEL_STATE_MAXIMIZED;
    }
    if (w == g_comp.focused_window) {
        uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
        if (s) *s = XDG_TOPLEVEL_STATE_ACTIVATED;
    }

    xdg_toplevel_send_configure(w->xdg_toplevel_res, (int32_t)content_w, (int32_t)content_h, &states);
    wl_array_release(&states);

    w->configure_serial = ++g_comp.next_configure_serial;
    xdg_surface_send_configure(w->xdg_surface_res, w->configure_serial);
}

/* Nur den Zustand (ACTIVATED/MAXIMIZED) melden, KEINE neue Groesse
 * vorschlagen: schickt die zuletzt vorgeschlagene Groesse erneut bzw. 0x0
 * ("Client waehlt selbst"), wenn noch keine Groesse vorgeschlagen wurde.
 * Gedacht fuer Fokuswechsel, wo der Compositor die Groesse nicht aendert. */
static void wayland_send_configure_state(crep_window_t* w) {
    wayland_send_configure(w, w->last_cfg_w, w->last_cfg_h);
}

/* Fenster-Zustandsaenderung (Groesse, maximiert, Fokus) an den Owner melden --
 * je nach Transportweg. Ersetzt die direkten vbus_signal_to(WINDOW_CONFIGURE)-
 * Aufrufe an den Stellen, wo das Fenster ein Wayland-Fenster sein kann. */
static void window_notify_configure(crep_window_t* w) {
    if (w->is_wayland) {
        wayland_send_configure(w, w->content_w, w->content_h);
        return;
    }
}

static void window_apply_maximize(crep_window_t* w) {
    uint32_t wa_x, wa_y, wa_w, wa_h;
    crep_get_work_area(&wa_x, &wa_y, &wa_w, &wa_h);

    w->x = wa_x;
    w->y = wa_y;
    w->w = wa_w;
    w->h = wa_h;
    w->content_x = (uint32_t)g_comp.display_cfg.ssd_border_w;
    w->content_y = (uint32_t)g_comp.display_cfg.ssd_titlebar_h;
    w->content_w = wa_w - (uint32_t)(g_comp.display_cfg.ssd_border_w * 2);
    w->content_h = wa_h - (uint32_t)(g_comp.display_cfg.ssd_titlebar_h + g_comp.display_cfg.ssd_border_w);

    if (!w->is_wayland) window_resize_shm(w);
    window_notify_configure(w);
}

void window_reapply_maximized_bounds(void) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        crep_window_t* w = &g_comp.windows[i];
        if (!w->active || w->is_layer_surface || w->fullscreen || !w->maximized) continue;
        dirty_expand_window(w);
        window_apply_maximize(w);
        dirty_expand_window(w);
        g_comp.needs_present = true;
    }
}

void window_place_initial(crep_window_t* w) {
    if (!w || w->is_layer_surface || w->fullscreen || w->maximized) return;

    uint32_t wa_x, wa_y, wa_w, wa_h;
    crep_get_work_area(&wa_x, &wa_y, &wa_w, &wa_h);

    /* Center inside the usable work area with a subtle cascade offset so
     * multiple newly opened windows don't stack directly on top of each other. */
    static uint32_t cascade_idx = 0;
    const int32_t step = (int32_t)((cascade_idx++ % 5u) * 28u) - 28;

    int32_t cx = (int32_t)wa_x + ((int32_t)wa_w - (int32_t)w->w) / 2 + step;
    int32_t cy = (int32_t)wa_y + ((int32_t)wa_h - (int32_t)w->h) / 2 + step;

    const int32_t max_x = (int32_t)(wa_x + wa_w) - (int32_t)w->w;
    const int32_t max_y = (int32_t)(wa_y + wa_h) - (int32_t)w->h;
    if (cx > max_x) cx = max_x;
    if (cy > max_y) cy = max_y;
    if (cx < (int32_t)wa_x) cx = (int32_t)wa_x;
    if (cy < (int32_t)wa_y) cy = (int32_t)wa_y;

    w->x = (uint32_t)cx;
    w->y = (uint32_t)cy;
}

void window_toggle_maximize(crep_window_t* w) {
    if (!w || w->is_layer_surface) return;
    if (g_comp.drag_window == w) g_comp.drag_window = NULL;

    if (!w->maximized) {
        w->saved_x = w->x;
        w->saved_y = w->y;
        w->saved_w = w->w;
        w->saved_h = w->h;
        w->saved_content_w = w->content_w;
        w->saved_content_h = w->content_h;
        dirty_expand_window(w); /* old bounds */
        w->maximized = true;
        window_apply_maximize(w);
        dirty_expand_window(w); /* new (maximized) bounds */
    } else {
        dirty_expand_window(w); /* old (maximized) bounds */
        w->maximized = false;
        w->x = w->saved_x;
        w->y = w->saved_y;
        w->w = w->saved_w;
        w->h = w->saved_h;
        w->content_w = w->saved_content_w;
        w->content_h = w->saved_content_h;
        dirty_expand_window(w); /* restored bounds */

        if (!w->is_wayland) window_resize_shm(w);
        window_notify_configure(w);
    }
    foreign_toplevel_notify_state(w);
    g_comp.needs_present = true;
}

void window_minimize(crep_window_t* w) {
    if (!w || w->is_layer_surface || w->minimized) return;

    if (g_comp.resize_window == w) g_comp.resize_window = NULL;
    if (g_comp.drag_window == w) g_comp.drag_window = NULL;
    if (g_comp.hover_btn_window == w) {
        g_comp.hover_btn_window = NULL;
        g_comp.hover_btn_idx = BTN_NONE_IDX;
    }
    if (g_comp.pressed_btn_window == w) {
        g_comp.pressed_btn_window = NULL;
        g_comp.pressed_btn_idx = BTN_NONE_IDX;
    }

    w->minimized = true;
    dirty_expand_window(w);
    g_comp.needs_present = true;

    if (g_comp.ptr_focus == w) ptr_clear_focus(); /* leave, solange Surface noch lebt */
    if (g_comp.kbd_focus == w) kbd_clear_focus();

    if (g_comp.focused_window == w) {
        g_comp.focused_window = NULL;
        if (w->is_wayland) {
            wayland_send_configure_state(w); /* ohne ACTIVATED */
        }
        window_focus_next();
    }

    foreign_toplevel_notify_state(w);

    if (g_comp.desktop_spawned && w->owner_realm_id != g_comp.desktop_realm_id) {
        const vbus_display_window_id_t notif = {.window_id = w->id, ._pad = 0};
        vbus_signal_to(
            VBUS_IFACE_DISPLAY, VBUS_DISP_WINDOW_MINIMIZED, realm_id, g_comp.desktop_realm_id, &notif, sizeof(notif)
        );
    }
}

void window_set_fullscreen(crep_window_t* w, bool fullscreen) {
    printf("window_set_fullscreen called\n");
    if (!w || w->is_layer_surface || w->fullscreen == fullscreen) return;
    if (g_comp.drag_window == w) g_comp.drag_window = NULL;
    if (g_comp.resize_window == w) g_comp.resize_window = NULL;

    dirty_expand_window(w);

    if (fullscreen) {
        if (!w->maximized) {
            w->saved_x = w->x;
            w->saved_y = w->y;
            w->saved_w = w->w;
            w->saved_h = w->h;
            w->saved_content_w = w->content_w;
            w->saved_content_h = w->content_h;
        }
        w->fullscreen = true;
        w->x = 0;
        w->y = 0;
        w->w = g_comp.info.width;
        w->h = g_comp.info.height;
        w->content_x = 0;
        w->content_y = 0;
        w->content_w = g_comp.info.width;
        w->content_h = g_comp.info.height;
        if (w->active) z_reposition(w_slot(w));
    } else {
        w->fullscreen = false;
        if (w->active) z_reposition(w_slot(w));
        if (w->maximized) {
            window_apply_maximize(w);
            dirty_expand_window(w);
            foreign_toplevel_notify_state(w);
            g_comp.needs_present = true;
            return;
        }
        w->x = w->saved_x;
        w->y = w->saved_y;
        w->w = w->saved_w;
        w->h = w->saved_h;
        w->content_x = (uint32_t)g_comp.display_cfg.ssd_border_w;
        w->content_y = (uint32_t)g_comp.display_cfg.ssd_titlebar_h;
        w->content_w = w->saved_content_w;
        w->content_h = w->saved_content_h;
    }

    if (!w->is_wayland) window_resize_shm(w);
    window_notify_configure(w);
    foreign_toplevel_notify_state(w);
    dirty_expand_window(w);
    g_comp.needs_present = true;
}

void window_restore(crep_window_t* w) {
    if (!w || w->is_layer_surface || !w->minimized) return;
    w->minimized = false;
    dirty_expand_window(w);
    g_comp.needs_present = true;

    foreign_toplevel_notify_state(w);

    if (g_comp.desktop_spawned && w->owner_realm_id != g_comp.desktop_realm_id) {
        const vbus_display_window_id_t notif = {.window_id = w->id, ._pad = 0};
        vbus_signal_to(
            VBUS_IFACE_DISPLAY, VBUS_DISP_WINDOW_RESTORED, realm_id, g_comp.desktop_realm_id, &notif, sizeof(notif)
        );
    }
}

static void window_toggle_minimize(crep_window_t* w) {
    if (w->minimized) {
        window_restore(w);
        window_set_focus(w);
    } else if (w != g_comp.focused_window) {
        window_set_focus(w);
    } else {
        window_minimize(w);
    }
}

/* --- Focus Management ----------------------------------------------------- */
void window_set_focus(crep_window_t* w) {
    if (!w || !w->active || w->is_layer_surface) return;
    if (g_comp.desktop_spawned && w->owner_realm_id == g_comp.desktop_realm_id) return;

    crep_window_t* prev = g_comp.focused_window;
    z_raise(w_slot(w));

    if (w == prev) {
        dirty_expand_window(w);
        g_comp.needs_present = true;
        if (!layer_shell_find_exclusive_kbd_surface()) kbd_set_focus(w);
        return;
    }

    if (prev) {
        dirty_expand_window(prev);
        if (prev->is_wayland) {
            /* prev ist noch nicht aus focused_window ausgetragen -- Zustand
             * fuer das Configure erst NACH dem Umschalten berechnen, siehe unten. */
        } else {
            const vbus_display_window_id_t notif = {.window_id = prev->id, ._pad = 0};
            vbus_signal_to(VBUS_IFACE_DISPLAY, VBUS_DISP_FOCUS_LOST, realm_id, prev->owner_realm_id, &notif,
                           sizeof(notif));
        }
    }

    g_comp.focused_window = w;
    dirty_expand_window(w);

    /* Wayland: ACTIVATED-State haengt an g_comp.focused_window, also erst
     * nach dem Umschalten Configure senden (prev ohne, w mit ACTIVATED). */
    if (prev && prev->is_wayland) wayland_send_configure_state(prev);

    if (w->is_wayland) {
        wayland_send_configure_state(w);
    }

    if (prev) foreign_toplevel_notify_state(prev);
    foreign_toplevel_notify_state(w);

    if (g_comp.desktop_spawned) {
        const vbus_display_window_focused_t focus_notif = {.window_id = w->id, .prev_window_id = prev ? prev->id : 0};
        vbus_signal_to(
            VBUS_IFACE_DISPLAY,
            VBUS_DISP_WINDOW_FOCUSED,
            realm_id,
            g_comp.desktop_realm_id,
            &focus_notif,
            sizeof(focus_notif)
        );
    }
    g_comp.needs_present = true;
    if (!layer_shell_find_exclusive_kbd_surface()) {
        kbd_set_focus(w);
    }
    wayland_pointer_constraints_update();
}

static void window_focus_next(void) {
    if (g_comp.z_count < 0 || g_comp.z_count > MAX_WINDOWS) return;
    for (int zi = g_comp.z_count - 1; zi >= 0; zi--) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (!w->active || !window_has_pixels(w) || w->minimized || w->is_layer_surface) continue;
        if (g_comp.desktop_spawned && w->owner_realm_id == g_comp.desktop_realm_id) continue;
        window_set_focus(w);
        return;
    }

    g_comp.focused_window = NULL;
    if (!layer_shell_find_exclusive_kbd_surface()) kbd_clear_focus();
    if (g_comp.desktop_spawned) {
        const vbus_display_window_focused_t notif = {.window_id = 0, .prev_window_id = 0};
        vbus_signal_to(
            VBUS_IFACE_DISPLAY, VBUS_DISP_WINDOW_FOCUSED, realm_id, g_comp.desktop_realm_id, &notif, sizeof(notif)
        );
    }
}

void window_cycle_focus(void) {
    /* Find lowest normal window below the current focused window in z_order,
     * effectively cycling through all visible toplevels on repeated Alt+Tab. */
    crep_window_t* candidate = NULL;
    for (int zi = 0; zi < g_comp.z_count; zi++) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (!w->active || w->is_layer_surface || w->minimized) continue;
        if (w == g_comp.focused_window) continue;
        candidate = w;
        break;
    }
    if (candidate) {
        window_set_focus(candidate);
    }
}

void compositor_emit_super_pressed(void) {
    vbus_signal(VBUS_IFACE_DISPLAY, "SuperPressed", realm_id, NULL, 0);
}

/* --- Wayland: Fenster schliessen (gemeinsamer Teardown-Pfad) --------------- */
/* Analog zu handle_destroy_window() weiter unten, aber ohne vbus-Notifications
 * an den Owner selbst (der Owner IST der Wayland-Client und wird stattdessen
 * ueber xdg_toplevel.close bzw. resource_destroy informiert/beendet). */

void wayland_window_teardown(crep_window_t* w) {
    if (!w || !w->in_use) return;
    const bool was_active = w->active;
    const bool was_layer = w->is_layer_surface;

    if (was_active) dirty_expand_window(w);
    if (!was_layer) foreign_toplevel_notify_closed(w);

    wayland_frame_callbacks_detach(w);
    wayland_window_release_held_buffer(w, false);
    window_free_shm(w);
    ptr_window_gone(w); /* kein leave: die Surface stirbt ohnehin mit */
    kbd_window_gone(w);

    if (g_comp.resize_window == w) g_comp.resize_window = NULL;
    if (g_comp.drag_window == w) g_comp.drag_window = NULL;
    if (g_comp.hover_btn_window == w) {
        g_comp.hover_btn_window = NULL;
        g_comp.hover_btn_idx = BTN_NONE_IDX;
    }
    if (g_comp.pressed_btn_window == w) {
        g_comp.pressed_btn_window = NULL;
        g_comp.pressed_btn_idx = BTN_NONE_IDX;
    }

    const bool was_focused = (g_comp.focused_window == w);
    if (was_focused) g_comp.focused_window = NULL;

    /* Detach remaining Wayland resources from this slot before releasing it. */
    if (w->wl_surface_res) wl_resource_set_user_data(w->wl_surface_res, NULL);
    if (w->xdg_surface_res) wl_resource_set_user_data(w->xdg_surface_res, NULL);
    if (w->xdg_toplevel_res) wl_resource_set_user_data(w->xdg_toplevel_res, NULL);
    if (w->layer_surface_res) wl_resource_set_user_data(w->layer_surface_res, NULL);
    w->wl_surface_res = NULL;
    w->xdg_surface_res = NULL;
    w->xdg_toplevel_res = NULL;
    w->layer_surface_res = NULL;

    z_remove(w_slot(w));
    if (was_active && g_comp.window_count > 0) g_comp.window_count--;
    w->active = false;
    w->in_use = false;
    g_comp.needs_present = true;

    if (was_layer) {
        layer_shell_arrange();
        layer_shell_update_keyboard_focus();
    } else if (was_focused) {
        window_focus_next();
    }
}


/* --- Dirty Region Helpers ------------------------------------------------- */
static void dirty_reset(void) {
    g_comp.dirty_region.x0 = INT32_MAX;
    g_comp.dirty_region.y0 = INT32_MAX;
    g_comp.dirty_region.x1 = INT32_MIN;
    g_comp.dirty_region.y1 = INT32_MIN;
}

static bool dirty_is_empty(void) {
    return g_comp.dirty_region.x1 <= g_comp.dirty_region.x0;
}

static void dirty_expand(int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
    if (x0 < g_comp.dirty_region.x0) g_comp.dirty_region.x0 = x0;
    if (y0 < g_comp.dirty_region.y0) g_comp.dirty_region.y0 = y0;
    if (x1 > g_comp.dirty_region.x1) g_comp.dirty_region.x1 = x1;
    if (y1 > g_comp.dirty_region.y1) g_comp.dirty_region.y1 = y1;
}

void dirty_expand_window(const crep_window_t* w) {
    if (!w || !w->active) return;
    dirty_expand((int32_t)w->x, (int32_t)w->y,
                 (int32_t)(w->x + w->w), (int32_t)(w->y + w->h));
}

void dirty_expand_content(const crep_window_t* w) {
    if (!w || !w->active) return;
    const int32_t x0 = (int32_t)(w->x + w->content_x);
    const int32_t y0 = (int32_t)(w->y + w->content_y);
    dirty_expand(x0, y0, x0 + (int32_t)w->content_w, y0 + (int32_t)w->content_h);
}

static void get_cursor_bounds(int32_t cx, int32_t cy, int32_t* x0, int32_t* y0, int32_t* x1, int32_t* y1) {
    if (g_xcursor_ok) {
        *x0 = cx - (int32_t)g_xcursor.xhot;
        *y0 = cy - (int32_t)g_xcursor.yhot;
        *x1 = *x0 + (int32_t)g_xcursor.width;
        *y1 = *y0 + (int32_t)g_xcursor.height;
    } else {
        *x0 = cx;
        *y0 = cy;
        *x1 = cx + 16;
        *y1 = cy + 16;
    }
}

static void dirty_expand_cursor(int32_t cx, int32_t cy) {
    int32_t x0, y0, x1, y1;
    get_cursor_bounds(cx, cy, &x0, &y0, &x1, &y1);
    dirty_expand(x0, y0, x1, y1);
}

void compositor_set_cursor_visible(bool visible) {
    const bool hidden = !visible;
    if (g_comp.cursor_hidden == hidden) return;
    g_comp.cursor_hidden = hidden;

    if (g_comp.hw_cursor) {
        uint32_t vis = visible ? 1u : 0u;
        ioctl(g_comp.fb, FB_IOCTL_CURSOR_VISIBLE, &vis);
    } else {
        dirty_expand_cursor(g_comp.prev_mx, g_comp.prev_my);
        dirty_expand_cursor(g_comp.mx, g_comp.my);
        g_comp.prev_mx = g_comp.mx;
        g_comp.prev_my = g_comp.my;
        g_comp.needs_present = true;
    }
}

void compositor_warp_cursor(int32_t x, int32_t y) {
    if (x < 0) x = 0;
    if (x >= (int32_t)g_comp.info.width) x = (int32_t)g_comp.info.width - 1;
    if (y < 0) y = 0;
    if (y >= (int32_t)g_comp.info.height) y = (int32_t)g_comp.info.height - 1;

    if (x == g_comp.mx && y == g_comp.my) return;

    const int32_t old_x = g_comp.mx;
    const int32_t old_y = g_comp.my;
    g_comp.mx = x;
    g_comp.my = y;
    g_comp.prev_mx = x;
    g_comp.prev_my = y;

    if (g_comp.hw_cursor) {
        fb_cursor_pos_t pos = {.x = x, .y = y};
        ioctl(g_comp.fb, FB_IOCTL_CURSOR_MOVE, &pos);
    } else if (!g_comp.cursor_hidden) {
        dirty_expand_cursor(old_x, old_y);
        dirty_expand_cursor(x, y);
        g_comp.needs_present = true;
    }
}

static void backbuf_blit_window(const crep_window_t* w) {
    const uint32_t sw = g_comp.info.width;
    const uint32_t sh = g_comp.info.height;

    uint32_t buf_w = 0, buf_h = 0, buf_stride = 0;
    if (w->held_shm_buf) wl_shm_buffer_begin_access(w->held_shm_buf);
    const uint32_t* src_pixels = window_get_pixels(w, &buf_w, &buf_h, &buf_stride);
    if (!src_pixels) {
        if (w->held_shm_buf) wl_shm_buffer_end_access(w->held_shm_buf);
        return;
    }

    const uint32_t eff_w = (buf_w < w->content_w) ? buf_w : w->content_w;
    const uint32_t eff_h = (buf_h < w->content_h) ? buf_h : w->content_h;

    const uint32_t content_x0 = w->x + w->content_x;
    const uint32_t content_y0 = w->y + w->content_y;

    int32_t dst_x0 = (int32_t)content_x0;
    int32_t dst_y0 = (int32_t)content_y0;
    int32_t dst_x1 = (int32_t)(content_x0 + eff_w);
    int32_t dst_y1 = (int32_t)(content_y0 + eff_h);

    /* Clip to both screen bounds and current dirty region */
    if (dst_x0 < g_comp.dirty_region.x0) dst_x0 = g_comp.dirty_region.x0;
    if (dst_y0 < g_comp.dirty_region.y0) dst_y0 = g_comp.dirty_region.y0;
    if (dst_x1 > g_comp.dirty_region.x1) dst_x1 = g_comp.dirty_region.x1;
    if (dst_y1 > g_comp.dirty_region.y1) dst_y1 = g_comp.dirty_region.y1;

    if (dst_x0 < 0) dst_x0 = 0;
    if (dst_y0 < 0) dst_y0 = 0;
    if (dst_x1 > (int32_t)sw) dst_x1 = (int32_t)sw;
    if (dst_y1 > (int32_t)sh) dst_y1 = (int32_t)sh;
    if (dst_x0 < dst_x1 && dst_y0 < dst_y1) {
        const uint32_t copy_w = (uint32_t)(dst_x1 - dst_x0);
        const uint32_t copy_bytes = copy_w * (uint32_t)sizeof(uint32_t);
        const uint32_t src_col = (uint32_t)dst_x0 - content_x0;
        if (window_is_transparent(w)) {
            for (uint32_t row = (uint32_t)dst_y0; row < (uint32_t)dst_y1; row++) {
                const uint32_t src_row = row - content_y0;
                const uint32_t* restrict src = &src_pixels[src_row * buf_stride + src_col];
                uint32_t* restrict dst = &g_comp.backbuf[row * sw + (uint32_t)dst_x0];
                for (uint32_t col = 0; col < copy_w; col++) {
                    dst[col] = color_blend_premul(src[col], dst[col]);
                }
            }
        } else {
            for (uint32_t row = (uint32_t)dst_y0; row < (uint32_t)dst_y1; row++) {
                const uint32_t src_row = row - content_y0;
                const uint32_t* src = &src_pixels[src_row * buf_stride + src_col];
                uint32_t* dst = &g_comp.backbuf[row * sw + (uint32_t)dst_x0];
                memcpy(dst, src, copy_bytes);
            }
        }
    }

    if (w->held_shm_buf) wl_shm_buffer_end_access(w->held_shm_buf);
}

static void backbuf_blit_cursor_pixels(
    const uint32_t* src_pixels, uint32_t w, uint32_t h, int32_t origin_x, int32_t origin_y
) {
    const int32_t sw = (int32_t)g_comp.info.width;
    const int32_t sh = (int32_t)g_comp.info.height;

    /* Clip the source rect to the screen once, outside any loop.
     * For a fully on-screen cursor (the common case) this eliminates all
     * per-pixel conditional branches in the inner loop. */
    int32_t col_start = 0, col_end = (int32_t)w;
    int32_t row_start = 0, row_end = (int32_t)h;

    if (origin_x < 0) col_start = -origin_x;
    if (origin_x + col_end > sw) col_end = sw - origin_x;
    if (origin_y < 0) row_start = -origin_y;
    if (origin_y + row_end > sh) row_end = sh - origin_y;

    if (col_start >= col_end || row_start >= row_end) return;

    for (int32_t row = row_start; row < row_end; row++) {
        const int32_t py = origin_y + row;
        for (int32_t col = col_start; col < col_end; col++) {
            const uint32_t fg = src_pixels[(uint32_t)row * w + (uint32_t)col];
            const uint8_t a = color_get_a(fg);
            if (a == 0) continue;

            const uint32_t idx = (uint32_t)py * (uint32_t)sw + (uint32_t)(origin_x + col);
            g_comp.backbuf[idx] = color_blend(fg, g_comp.backbuf[idx], a);
        }
    }
}

static void backbuf_draw_cursor(void) {
    if (g_xcursor_ok) {
        backbuf_blit_cursor_pixels(
            g_xcursor.pixels, g_xcursor.width, g_xcursor.height, g_comp.mx - g_xcursor.xhot, g_comp.my - g_xcursor.yhot
        );
    } else {
        backbuf_blit_cursor_pixels(g_cursor_pixels, 16, 16, g_comp.mx, g_comp.my);
    }
}

static uint32_t get_glyph_index(uint32_t unicode) {
    for (int i = 0; i < 4; i++) {
        const lv_font_fmt_txt_cmap_t* cmap = &cmaps[i];
        if (unicode >= cmap->range_start && unicode < (cmap->range_start + cmap->range_length)) {
            return unicode - cmap->range_start + cmap->glyph_id_start;
        }
    }
    return 0;
}

static void ssd_draw_glyph(const uint32_t px, const uint32_t py, const char ch, const uint32_t color) {
    const uint32_t idx = get_glyph_index((uint8_t)ch);
    const lv_font_fmt_txt_glyph_dsc_t* dsc = &glyph_dsc[idx];
    if (dsc->box_w == 0 || dsc->box_h == 0) return;

    const uint32_t sw = g_comp.info.width;
    const uint32_t sh = g_comp.info.height;

    const int32_t start_y = (int32_t)py + (FONT_LINE_HEIGHT - FONT_BASE_LINE) - dsc->box_h - dsc->ofs_y;
    const int32_t start_x = (int32_t)px + dsc->ofs_x;
    uint32_t bit_ptr = dsc->bitmap_index * 8;

    for (uint16_t row = 0; row < dsc->box_h; row++) {
        const int32_t cy = start_y + row;
        for (uint16_t col = 0; col < dsc->box_w; col++) {
            const int32_t cx = start_x + col;
            const uint8_t byte_val = glyph_bitmap[bit_ptr / 8];
            const uint8_t alpha4 = ((bit_ptr % 8) == 0) ? ((byte_val >> 4) & 0x0F) : (byte_val & 0x0F);
            bit_ptr += 4;

            if (alpha4 > 0 && cy >= 0 && (uint32_t)cy < sh && cx >= 0 && (uint32_t)cx < sw) {
                const uint32_t buf_idx = (uint32_t)cy * sw + (uint32_t)cx;
                const uint8_t alpha8 = (alpha4 * 255) / 15;
                g_comp.backbuf[buf_idx] = color_blend(color, g_comp.backbuf[buf_idx], alpha8);
            }
        }
    }
}

static uint32_t ssd_text_width(const char* s) {
    uint32_t total_width = 0;
    for (; s && *s; s++) {
        total_width += (glyph_dsc[get_glyph_index((uint8_t)*s)].adv_w + 8) / 16;
    }
    return total_width;
}

static void ssd_fill_circle_aa(uint32_t cx, uint32_t cy, uint32_t r, uint32_t color) {
    const uint32_t sw = g_comp.info.width;
    const uint32_t sh = g_comp.info.height;
    const float rf = (float)r;
    const int32_t ri = (int32_t)r + 1;

    for (int32_t dy = -ri; dy <= ri; dy++) {
        int32_t py = (int32_t)cy + dy;
        if (py < 0 || (uint32_t)py >= sh) continue;

        for (int32_t dx = -ri; dx <= ri; dx++) {
            const int32_t px = (int32_t)cx + dx;
            if (px < 0 || (uint32_t)px >= sw) continue;

            float dist = sqrtf((float)(dx * dx + dy * dy));
            float cover = rf + 0.5f - dist;
            if (cover <= 0.0f) continue;
            if (cover > 1.0f) cover = 1.0f;

            const uint8_t a = (uint8_t)(cover * (float)color_get_a(color) + 0.5f);
            const uint32_t idx = (uint32_t)py * sw + (uint32_t)px;
            g_comp.backbuf[idx] = color_blend(color, g_comp.backbuf[idx], a);
        }
    }
}

static void ssd_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    const uint32_t sw = g_comp.info.width;
    const uint32_t sh = g_comp.info.height;
    const uint32_t x1 = x + w > sw ? sw : x + w;
    const uint32_t y1 = y + h > sh ? sh : y + h;

    if (x >= x1 || y >= y1) return;
    const uint32_t run = x1 - x;

    uint32_t* first = &g_comp.backbuf[y * sw + x];
    fill_u32(first, color, run);
    for (uint32_t row = y + 1; row < y1; row++) {
        memcpy(&g_comp.backbuf[row * sw + x], first, run * sizeof(uint32_t));
    }
}

/* --- Server-Side Decorations (SSD) ---------------------------------------- */
static int hit_test_titlebar_buttons(const crep_window_t* w, int32_t x, int32_t y) {
    if (x >= (int32_t)w->btn_close.x && x < (int32_t)(w->btn_close.x + w->btn_close.w) &&
        y >= (int32_t)w->btn_close.y && y < (int32_t)(w->btn_close.y + w->btn_close.h))
        return BTN_CLOSE_IDX;
    if (x >= (int32_t)w->btn_maximize.x && x < (int32_t)(w->btn_maximize.x + w->btn_maximize.w) &&
        y >= (int32_t)w->btn_maximize.y && y < (int32_t)(w->btn_maximize.y + w->btn_maximize.h))
        return BTN_MAXIMIZE_IDX;
    if (x >= (int32_t)w->btn_minimize.x && x < (int32_t)(w->btn_minimize.x + w->btn_minimize.w) &&
        y >= (int32_t)w->btn_minimize.y && y < (int32_t)(w->btn_minimize.y + w->btn_minimize.h))
        return BTN_MINIMIZE_IDX;
    return BTN_NONE_IDX;
}

static void ssd_draw_decorations(crep_window_t* w) {
    const display_config_t* cfg = &g_comp.display_cfg;
    const bool is_focused = (g_comp.focused_window == w);

    // Background
    const uint32_t tb_color = is_focused ? cfg->ssd_color_titlebar : cfg->ssd_color_titlebar_inactive;
    ssd_fill_rect(w->x, w->y, w->w, cfg->ssd_titlebar_h, tb_color);

    // Title Text
    const uint32_t title_fg = is_focused ? cfg->ssd_color_title_fg : color_darken(cfg->ssd_color_title_fg, 90);
    const uint32_t text_w = ssd_text_width(w->title);
    int32_t title_x = (int32_t)w->x + ((int32_t)w->w - (int32_t)text_w) / 2;
    if (title_x < (int32_t)w->x) title_x = (int32_t)w->x;

    uint32_t gx = (uint32_t)title_x;
    const uint32_t title_y = w->y + (cfg->ssd_titlebar_h - FONT_LINE_HEIGHT) / 2;
    for (const char* p = w->title; *p; p++) {
        ssd_draw_glyph(gx, title_y, *p, title_fg);
        gx += (glyph_dsc[get_glyph_index((uint8_t)*p)].adv_w + 8) / 16;
    }

    // Buttons
    const uint32_t btn_r = cfg->ssd_btn_size / 2;
    const uint32_t btn_cy = w->y + cfg->ssd_titlebar_h / 2;
    const uint32_t cx_close = w->x + w->w - cfg->ssd_btn_right_pad - btn_r;
    const uint32_t cx_max = cx_close - cfg->ssd_btn_size - cfg->ssd_btn_margin;
    const uint32_t cx_min = cx_max - cfg->ssd_btn_size - cfg->ssd_btn_margin;

    uint32_t col_close = is_focused ? cfg->ssd_color_btn_close : color_darken(cfg->ssd_color_btn_close, 80);
    uint32_t col_max = is_focused ? cfg->ssd_color_btn_maximize : color_darken(cfg->ssd_color_btn_maximize, 80);
    uint32_t col_min = is_focused ? cfg->ssd_color_btn_minimize : color_darken(cfg->ssd_color_btn_minimize, 80);

    const bool hover = (g_comp.hover_btn_window == w);
    const bool pressed = (g_comp.pressed_btn_window == w);

    if (pressed && g_comp.pressed_btn_idx == 0)
        col_close = color_lighten(col_close, 160);
    else if (hover && g_comp.hover_btn_idx == 0)
        col_close = color_lighten(col_close, 60);

    if (pressed && g_comp.pressed_btn_idx == 1)
        col_max = color_lighten(col_max, 160);
    else if (hover && g_comp.hover_btn_idx == 1)
        col_max = color_lighten(col_max, 60);

    if (pressed && g_comp.pressed_btn_idx == 2)
        col_min = color_lighten(col_min, 160);
    else if (hover && g_comp.hover_btn_idx == 2)
        col_min = color_lighten(col_min, 60);

    ssd_fill_circle_aa(cx_close, btn_cy, btn_r, col_close);
    ssd_fill_circle_aa(cx_max, btn_cy, btn_r, col_max);
    ssd_fill_circle_aa(cx_min, btn_cy, btn_r, col_min);

    backbuf_blit_cursor_pixels(window_close_symbolic_16px, 16, 16, cx_close - 8, btn_cy - 8);
    backbuf_blit_cursor_pixels(window_maximize_symbolic_16px, 16, 16, cx_max - 8, btn_cy - 8);
    backbuf_blit_cursor_pixels(window_minimize_symbolic_16px, 16, 16, cx_min - 8, btn_cy - 8);

    w->btn_close = (rect_t){cx_close - btn_r, btn_cy - btn_r, cfg->ssd_btn_size, cfg->ssd_btn_size};
    w->btn_maximize = (rect_t){cx_max - btn_r, btn_cy - btn_r, cfg->ssd_btn_size, cfg->ssd_btn_size};
    w->btn_minimize = (rect_t){cx_min - btn_r, btn_cy - btn_r, cfg->ssd_btn_size, cfg->ssd_btn_size};

    // Borders
    ssd_fill_rect(w->x, w->y + cfg->ssd_titlebar_h - 1, w->w, 1, cfg->ssd_color_border); // Bottom title
    ssd_fill_rect(w->x, w->y, 1, w->h, cfg->ssd_color_border);                           // Left
    if (w->w > 0) ssd_fill_rect(w->x + w->w - 1, w->y, 1, w->h, cfg->ssd_color_border);  // Right
    if (w->h > 0) ssd_fill_rect(w->x, w->y + w->h - 1, w->w, 1, cfg->ssd_color_border);  // Bottom
}

static void composite_frame(void);

static int on_fb_writable(int fd, uint32_t mask, void* data) {
    (void)fd;
    (void)mask;
    (void)data;

    g_comp.flip_in_flight = false;
    if (g_comp.fb_source) {
        wl_event_source_fd_update(g_comp.fb_source, 0);
    }
    wayland_send_frame_callbacks();

    if (g_comp.needs_present) {
        composite_frame();
    }
    return 0;
}

static void fb_present_commit(void) {
    CHRONOS_CP_PHASE("crep.comp", "fb_blit_end");
    int rc = ioctl(g_comp.fb, FB_IOCTL_PRESENT_ASYNC, NULL);
    CHRONOS_CP_PHASE("crep.comp", "fb_present_end");

    if (rc == 0) {
        g_comp.flip_in_flight = true;
        if (g_comp.fb_source) {
            wl_event_source_fd_update(g_comp.fb_source, WL_EVENT_WRITABLE);
        }
        dirty_reset();
        g_comp.needs_present = false;
        return;
    }

    if (rc == 1) {
        dirty_reset();
        g_comp.needs_present = false;
        return;
    }

    if (rc == -EBUSY || (rc == -1 && errno == EBUSY)) {
        g_comp.flip_in_flight = true;
        g_comp.needs_present = true;
        if (g_comp.fb_source) {
            wl_event_source_fd_update(g_comp.fb_source, WL_EVENT_WRITABLE);
        }
        return;
    }

    if (rc == -EUNSUPPORTED || rc == -ENOTTY ||
        (rc == -1 && (errno == EUNSUPPORTED || errno == ENOTTY))) {
        ioctl(g_comp.fb, FB_IOCTL_PRESENT, NULL);
        dirty_reset();
        g_comp.needs_present = false;
    }
}

static void fb_blit_direct_commit(const fb_blit_t* blit) {
    if (!g_comp.direct_blit_disabled) {
        CHRONOS_CP_PHASE("crep.comp", "fb_blit_end");
        const int rc = ioctl(g_comp.fb, FB_IOCTL_BLIT_DIRECT, (void*)blit);
        CHRONOS_CP_PHASE("crep.comp", "fb_present_end");
        if (rc == 0) {
            dirty_reset();
            g_comp.needs_present = false;
            return;
        }
        if (rc == -EUNSUPPORTED || rc == -ENOTTY ||
            (rc == -1 && (errno == EUNSUPPORTED || errno == ENOTTY))) {
            g_comp.direct_blit_disabled = true;
        }
    }

    ioctl(g_comp.fb, FB_IOCTL_BLIT, (void*)blit);
    fb_present_commit();
}

static void composite_frame(void) {
    if (g_comp.flip_in_flight) return;

    const int32_t sw = (int32_t)g_comp.info.width;
    const int32_t sh = (int32_t)g_comp.info.height;

    /* Clamp dirty region to screen bounds */
    if (g_comp.dirty_region.x0 < 0) g_comp.dirty_region.x0 = 0;
    if (g_comp.dirty_region.y0 < 0) g_comp.dirty_region.y0 = 0;
    if (g_comp.dirty_region.x1 > sw) g_comp.dirty_region.x1 = sw;
    if (g_comp.dirty_region.y1 > sh) g_comp.dirty_region.y1 = sh;

    if (dirty_is_empty()) {
        g_comp.needs_present = false;
        return;
    }

    uint32_t dr_x = (uint32_t)g_comp.dirty_region.x0;
    uint32_t dr_y = (uint32_t)g_comp.dirty_region.y0;
    uint32_t dr_w = (uint32_t)(g_comp.dirty_region.x1 - g_comp.dirty_region.x0);
    uint32_t dr_h = (uint32_t)(g_comp.dirty_region.y1 - g_comp.dirty_region.y0);

    /* Fast-path: if the topmost visible window's opaque content covers the
     * entire dirty rect, blit straight from its buffer (zero-copy wl_shm or
     * w->pixels) to /dev/fb0 without going through g_comp.backbuf. When no
     * software cursor overlaps, FB_IOCTL_BLIT_DIRECT writes straight to VRAM
     * in a single copy (bypassing the kernel shadow backbuffer too). */
    crep_window_t* top = NULL;
    for (int zi = g_comp.z_count - 1; zi >= 0; zi--) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (w->active && window_has_pixels(w) && !w->minimized) {
            top = w;
            break;
        }
    }

    if (top && !window_is_transparent(top)) {
        uint32_t top_bw = 0, top_bh = 0, top_stride = 0;
        if (top->held_shm_buf) wl_shm_buffer_begin_access(top->held_shm_buf);
        const uint32_t* top_pixels = window_get_pixels(top, &top_bw, &top_bh, &top_stride);

        if (top_pixels) {
            const uint32_t eff_w = (top_bw < top->content_w) ? top_bw : top->content_w;
            const uint32_t eff_h = (top_bh < top->content_h) ? top_bh : top->content_h;
            const uint32_t cx0 = top->x + top->content_x;
            const uint32_t cy0 = top->y + top->content_y;
            const uint32_t cx1 = cx0 + eff_w;
            const uint32_t cy1 = cy0 + eff_h;

            if (cx0 <= dr_x && cy0 <= dr_y && cx1 >= dr_x + dr_w && cy1 >= dr_y + dr_h) {
                int32_t cur_x0 = 0, cur_y0 = 0, cur_x1 = 0, cur_y1 = 0;
                bool cursor_hits_dirty = false;
                if (!g_comp.hw_cursor && !g_comp.cursor_hidden) {
                    get_cursor_bounds(g_comp.mx, g_comp.my, &cur_x0, &cur_y0, &cur_x1, &cur_y1);
                    if (cur_x0 < 0) cur_x0 = 0;
                    if (cur_y0 < 0) cur_y0 = 0;
                    if (cur_x1 > sw) cur_x1 = sw;
                    if (cur_y1 > sh) cur_y1 = sh;

                    cursor_hits_dirty =
                    (cur_x0 < cur_x1 && cur_y0 < cur_y1 &&
                        cur_x1 > (int32_t)dr_x && cur_x0 < (int32_t)(dr_x + dr_w) &&
                        cur_y1 > (int32_t)dr_y && cur_y0 < (int32_t)(dr_y + dr_h));
                }

                if (!cursor_hits_dirty ||
                    (cur_x0 >= (int32_t)cx0 && cur_y0 >= (int32_t)cy0 &&
                        cur_x1 <= (int32_t)cx1 && cur_y1 <= (int32_t)cy1)) {
                    top->dirty = false;
                    g_comp.prev_mx = g_comp.mx;
                    g_comp.prev_my = g_comp.my;

                    CHRONOS_CP_PHASE("crep.comp", "sw_compose_end");

                    if (!cursor_hits_dirty) {
                        fb_blit_t blit = {
                            .pixels     = &top_pixels[(dr_y - cy0) * top_stride + (dr_x - cx0)],
                            .src_stride = top_stride,
                            .src_height = dr_h,
                            .dst_x      = dr_x,
                            .dst_y      = dr_y,
                            .width      = dr_w,
                            .height     = dr_h,
                        };
                        fb_blit_direct_commit(&blit);
                    } else {
                        /* Ensure cursor rect is a subset of dr so kernel back_ dirty
                         * bounding box contains no stale pixels outside dr. */
                        uint32_t dr_x1 = dr_x + dr_w;
                        uint32_t dr_y1 = dr_y + dr_h;
                        if ((uint32_t)cur_x0 < dr_x) dr_x = (uint32_t)cur_x0;
                        if ((uint32_t)cur_y0 < dr_y) dr_y = (uint32_t)cur_y0;
                        if ((uint32_t)cur_x1 > dr_x1) dr_x1 = (uint32_t)cur_x1;
                        if ((uint32_t)cur_y1 > dr_y1) dr_y1 = (uint32_t)cur_y1;
                        dr_w = dr_x1 - dr_x;
                        dr_h = dr_y1 - dr_y;

                        fb_blit_t blit = {
                            .pixels     = &top_pixels[(dr_y - cy0) * top_stride + (dr_x - cx0)],
                            .src_stride = top_stride,
                            .src_height = dr_h,
                            .dst_x      = dr_x,
                            .dst_y      = dr_y,
                            .width      = dr_w,
                            .height     = dr_h,
                        };
                        ioctl(g_comp.fb, FB_IOCTL_BLIT, &blit);

                        const uint32_t cw = (uint32_t)(cur_x1 - cur_x0);
                        const uint32_t ch = (uint32_t)(cur_y1 - cur_y0);
                        const uint32_t cbytes = cw * (uint32_t)sizeof(uint32_t);
                        for (uint32_t row = (uint32_t)cur_y0; row < (uint32_t)cur_y1; row++) {
                            memcpy(&g_comp.backbuf[row * (uint32_t)sw + (uint32_t)cur_x0],
                                   &top_pixels[(row - cy0) * top_stride + ((uint32_t)cur_x0 - cx0)],
                                   cbytes);
                        }
                        backbuf_draw_cursor();

                        fb_blit_t cur_blit = {
                            .pixels     = &g_comp.backbuf[(uint32_t)cur_y0 * (uint32_t)sw + (uint32_t)cur_x0],
                            .src_stride = (uint32_t)sw,
                            .src_height = ch,
                            .dst_x      = (uint32_t)cur_x0,
                            .dst_y      = (uint32_t)cur_y0,
                            .width      = cw,
                            .height     = ch,
                        };
                        ioctl(g_comp.fb, FB_IOCTL_BLIT, &cur_blit);
                        fb_present_commit();
                    }

                    if (top->held_shm_buf) wl_shm_buffer_end_access(top->held_shm_buf);
                    return;
                }
            }
        }
        if (top->held_shm_buf) wl_shm_buffer_end_access(top->held_shm_buf);
    }

    /* Skip background fill if any visible opaque window's bounding box
     * completely covers the dirty rect. */
    bool dirty_covered = false;
    for (int zi = g_comp.z_count - 1; zi >= 0; zi--) {
        const crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (!w->active || !window_has_pixels(w) || w->minimized || window_is_transparent(w)) continue;
        if (w->x <= dr_x && w->y <= dr_y &&
            w->x + w->w >= dr_x + dr_w && w->y + w->h >= dr_y + dr_h) {
            dirty_covered = true;
            break;
        }
    }

    if (!dirty_covered) {
        const uint32_t bg = g_comp.display_cfg.bg_color;
        uint32_t* const first_row = &g_comp.backbuf[dr_y * (uint32_t)sw + dr_x];
        fill_u32(first_row, bg, dr_w);
        for (uint32_t row = dr_y + 1; row < dr_y + dr_h; row++) {
            memcpy(&g_comp.backbuf[row * (uint32_t)sw + dr_x], first_row, dr_w * sizeof(uint32_t));
        }
    }

    /* Composite all windows whose bounding box intersects the dirty rect. */
    for (int zi = 0; zi < g_comp.z_count; zi++) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (!w->active || !window_has_pixels(w) || w->minimized) continue;

        if ((int32_t)(w->x + w->w) <= g_comp.dirty_region.x0 ||
            (int32_t)w->x >= g_comp.dirty_region.x1 ||
            (int32_t)(w->y + w->h) <= g_comp.dirty_region.y0 ||
            (int32_t)w->y >= g_comp.dirty_region.y1)
            continue;

        backbuf_blit_window(w);
        if (window_has_ssd(w)) {
            const uint32_t cx0 = w->x + w->content_x;
            const uint32_t cy0 = w->y + w->content_y;
            const uint32_t cx1 = cx0 + w->content_w;
            const uint32_t cy1 = cy0 + w->content_h;
            if (dr_x < cx0 || dr_y < cy0 || dr_x + dr_w > cx1 || dr_y + dr_h > cy1) {
                ssd_draw_decorations(w);
            }
        }
        w->dirty = false;
    }

    if (!g_comp.hw_cursor && !g_comp.cursor_hidden) backbuf_draw_cursor();
    g_comp.prev_mx = g_comp.mx;
    g_comp.prev_my = g_comp.my;

    CHRONOS_CP_PHASE("crep.comp", "sw_compose_end");

    fb_blit_t blit = {
        .pixels     = &g_comp.backbuf[dr_y * (uint32_t)sw + dr_x],
        .src_stride = (uint32_t)sw,
        .src_height = dr_h,
        .dst_x      = dr_x,
        .dst_y      = dr_y,
        .width      = dr_w,
        .height     = dr_h,
    };
    fb_blit_direct_commit(&blit);
}

/* --- Input Handling ------------------------------------------------------- */
crep_window_t* find_window_at(int32_t x, int32_t y) {
    for (int zi = g_comp.z_count - 1; zi >= 0; zi--) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (!w->active || !window_has_pixels(w) || w->minimized) continue;
        if (x >= (int32_t)w->x && x < (int32_t)(w->x + w->w) &&
            y >= (int32_t)w->y && y < (int32_t)(w->y + w->h)) {
            if (!window_point_in_input_region(w, x, y)) continue;
            return w;
        }
    }
    return NULL;
}

static bool is_titlebar_hit(const crep_window_t* w, int32_t x, int32_t y) {
    return window_has_ssd(w) && x >= (int32_t)w->x && x < (int32_t)(w->x + w->w) && y >= (int32_t)w->y &&
        y < (int32_t)(w->y + w->content_y);
}

resize_edge_t hit_test_resize_edge(const crep_window_t* w, int32_t mx, int32_t my) {
    if (!window_has_ssd(w) || w->maximized) return RESIZE_NONE;

    const int32_t wx = (int32_t)w->x;
    const int32_t wy = (int32_t)w->y;
    const int32_t ww = (int32_t)w->w;
    const int32_t wh = (int32_t)w->h;

    if (mx < wx || mx >= wx + ww || my < wy || my >= wy + wh) return RESIZE_NONE;

    const bool on_left = (mx - wx) < RESIZE_ZONE;
    const bool on_right = (wx + ww - mx) <= RESIZE_ZONE;
    const bool on_bottom = (wy + wh - my) <= RESIZE_ZONE;

    if (!on_left && !on_right && !on_bottom) return RESIZE_NONE;

    const bool near_left = (mx - wx) < RESIZE_CORNER;
    const bool near_right = (wx + ww - mx) <= RESIZE_CORNER;

    if (on_bottom && near_left) return RESIZE_SW;
    if (on_bottom && near_right) return RESIZE_SE;
    if (on_bottom) return RESIZE_S;
    if (on_left) return RESIZE_W;
    if (on_right) return RESIZE_E;

    return RESIZE_NONE;
}

static void window_apply_resize(
    crep_window_t* w,
    int32_t new_x, int32_t new_y,
    int32_t new_w, int32_t new_h
) {
    const display_config_t* cfg = &g_comp.display_cfg;
    const int32_t frame_h = cfg->ssd_titlebar_h + cfg->ssd_border_w;
    const int32_t frame_lr = cfg->ssd_border_w * 2;

    const uint32_t new_cw = (uint32_t)(new_w - frame_lr);
    const uint32_t new_ch = (uint32_t)(new_h - frame_h);

    const bool size_changed = (new_cw != w->content_w || new_ch != w->content_h);

    dirty_expand_window(w); /* old bounds */
    w->x = (uint32_t)new_x;
    w->y = (uint32_t)new_y;
    w->w = (uint32_t)new_w;
    w->h = (uint32_t)new_h;
    dirty_expand_window(w); /* new bounds */

    if (size_changed) {
        w->content_w = new_cw;
        w->content_h = new_ch;
        if (!w->is_wayland) window_resize_shm(w);
        window_notify_configure(w);
    }

    g_comp.needs_present = true;
}

static void handle_resize_move(int32_t mx, int32_t my) {
    crep_window_t* w = g_comp.resize_window;
    const display_config_t* cfg = &g_comp.display_cfg;

    const int32_t dx = mx - g_comp.resize_grab_x;
    const int32_t dy = my - g_comp.resize_grab_y;

    const int32_t frame_h = cfg->ssd_titlebar_h + cfg->ssd_border_w;
    const int32_t frame_lr = cfg->ssd_border_w * 2;
    const int32_t min_w = (int32_t)MIN_CONTENT_W + frame_lr;
    const int32_t min_h = (int32_t)MIN_CONTENT_H + frame_h;

    int32_t new_x = (int32_t)g_comp.resize_orig_x;
    int32_t new_y = (int32_t)g_comp.resize_orig_y;
    int32_t new_w = (int32_t)g_comp.resize_orig_w;
    int32_t new_h = (int32_t)g_comp.resize_orig_h;

    const resize_edge_t e = g_comp.resize_edge;

    if (e == RESIZE_E || e == RESIZE_SE) {
        new_w += dx;
        if (new_w < min_w) new_w = min_w;
        if (new_x + new_w > (int32_t)g_comp.info.width)
            new_w = (int32_t)g_comp.info.width - new_x;
    } else if (e == RESIZE_W || e == RESIZE_SW) {
        const int32_t fixed_right = (int32_t)g_comp.resize_orig_x + (int32_t)g_comp.resize_orig_w;
        new_x += dx;
        if (new_x < 0) new_x = 0;
        new_w = fixed_right - new_x;
        if (new_w < min_w) {
            new_x = fixed_right - min_w;
            new_w = min_w;
        }
    }

    if (e == RESIZE_S || e == RESIZE_SE || e == RESIZE_SW) {
        new_h += dy;
        if (new_h < min_h) new_h = min_h;
        if (new_y + new_h > (int32_t)g_comp.info.height)
            new_h = (int32_t)g_comp.info.height - new_y;
    }

    window_apply_resize(w, new_x, new_y, new_w, new_h);
}

static void handle_mouse_move(
    const mice_event* ev, crep_window_t** out_coalesced_win, vbus_display_input_event_t* out_payload
) {
    g_comp.mx += ev->dx;
    g_comp.my += ev->dy;
    if (g_comp.mx < 0) g_comp.mx = 0;
    if (g_comp.mx >= (int32_t)g_comp.info.width) g_comp.mx = (int32_t)g_comp.info.width - 1;
    if (g_comp.my < 0) g_comp.my = 0;
    if (g_comp.my >= (int32_t)g_comp.info.height) g_comp.my = (int32_t)g_comp.info.height - 1;

    wayland_pointer_clamp_confined(&g_comp.mx, &g_comp.my);

    crep_window_t* prev_hover_win = g_comp.hover_btn_window;
    int prev_hover_idx = g_comp.hover_btn_idx;
    g_comp.hover_btn_window = NULL;
    g_comp.hover_btn_idx = BTN_NONE_IDX;

    for (int wi = g_comp.z_count - 1; wi >= 0; wi--) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[wi]];
        if (!w->active || !window_has_pixels(w) || !window_has_ssd(w) || w->minimized) continue;
        if (!is_titlebar_hit(w, g_comp.mx, g_comp.my)) continue;

        int btn = hit_test_titlebar_buttons(w, g_comp.mx, g_comp.my);
        if (btn >= 0) {
            g_comp.hover_btn_window = w;
            g_comp.hover_btn_idx = btn;
            break;
        }
    }

    if (g_comp.hover_btn_window != prev_hover_win || g_comp.hover_btn_idx != prev_hover_idx) {
        if (prev_hover_win) dirty_expand_window(prev_hover_win);
        if (g_comp.hover_btn_window) dirty_expand_window(g_comp.hover_btn_window);
        g_comp.needs_present = true;
    }

    if (g_comp.drag_window) {
        crep_window_t* w = g_comp.drag_window;
        const int32_t nx = g_comp.mx - g_comp.drag_grab_x;
        const int32_t ny = g_comp.my - g_comp.drag_grab_y;
        const int32_t min_x = (int32_t)g_comp.struts.left;
        const int32_t min_y = (int32_t)g_comp.struts.top;
        const int32_t max_x = (int32_t)g_comp.info.width - (int32_t)g_comp.struts.right - (int32_t)w->w;
        const int32_t max_y = (int32_t)g_comp.info.height - (int32_t)w->h;

        int32_t clamped_x = nx;
        int32_t clamped_y = ny;
        if (clamped_x > max_x) clamped_x = max_x;
        if (clamped_y > max_y) clamped_y = max_y;
        if (clamped_x < min_x) clamped_x = min_x;
        if (clamped_y < min_y) clamped_y = min_y;

        dirty_expand_window(w); /* old position */
        w->x = (uint32_t)clamped_x;
        w->y = (uint32_t)clamped_y;
        dirty_expand_window(w); /* new position */
        g_comp.needs_present = true;
        return;
    }

    if (g_comp.resize_window) {
        handle_resize_move(g_comp.mx, g_comp.my);
        return;
    }

    crep_window_t* target = find_window_at(g_comp.mx, g_comp.my);
    if (target) {
        const int32_t lx = g_comp.mx - (int32_t)(target->x + target->content_x);
        const int32_t ly = g_comp.my - (int32_t)(target->y + target->content_y);
        if (lx >= 0 && ly >= 0 && (uint32_t)lx < target->content_w && (uint32_t)ly < target->content_h) {
            *out_coalesced_win = target;
            *out_payload = (vbus_display_input_event_t){target->id, lx, ly, ev->buttons, ev->type};
        }
    }
}

/* --- Mouse Event Handler (integrated into wl_event_loop) ------------------ */
static bool process_mouse_events(const mice_event* events, size_t count) {
    if (count == 0) return false;
    bool moved = false;
    bool pending_wl_motion = false;
    int32_t rel_dx = 0;
    int32_t rel_dy = 0;
    crep_window_t* coalesced_win = NULL;
    vbus_display_input_event_t coalesced_payload = {0};

    for (size_t i = 0; i < count; i++) {
        const mice_event* ev = &events[i];

        if (ev->type == MICE_EVENT_MOVE) {
            rel_dx += ev->dx;
            rel_dy += ev->dy;
            if (!wayland_pointer_is_locked()) {
                handle_mouse_move(ev, &coalesced_win, &coalesced_payload);
                moved = true;
            }
            pending_wl_motion = true;
            g_comp.last_buttons = ev->buttons;
            continue;
        }

        if (pending_wl_motion) {
            seat_pointer_motion_delta(rel_dx, rel_dy);
            rel_dx = 0;
            rel_dy = 0;
            pending_wl_motion = false;
        }

        const uint8_t pressed = (uint8_t)(ev->buttons & ~g_comp.last_buttons);
        const uint8_t released = (uint8_t)(~ev->buttons & g_comp.last_buttons);
        g_comp.last_buttons = ev->buttons;

        /* --- Wayland-Pointer: Releases ----------------------------------------
         * Ein Release muss den Client IMMER erreichen, wenn er den zugehoerigen
         * Press gesehen hat -- auch wenn die Schleife unten per `continue`
         * abbricht (SSD-Grab-Ende). seat_pointer_buttons() filtert selbst:
         * es reicht nur Releases weiter, deren Press der Client bekam. */
        if (released) seat_pointer_buttons(released, ev->buttons);

        if ((pressed & 1) && !g_comp.drag_window && !g_comp.resize_window &&
            !wayland_pointer_is_constrained()) {
            crep_window_t* w = find_window_at(g_comp.mx, g_comp.my);
            if (w) {
                if (w->is_layer_surface) {
                    if (w->layer_current.keyboard_interactivity ==
                            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
                        !layer_shell_find_exclusive_kbd_surface()) {
                        kbd_set_focus(w);
                    }
                } else {
                    if (!g_comp.desktop_spawned || w->owner_realm_id != g_comp.desktop_realm_id)
                        window_set_focus(w);
                }

                resize_edge_t edge = hit_test_resize_edge(w, g_comp.mx, g_comp.my);
                if (edge != RESIZE_NONE) {
                    g_comp.resize_window = w;
                    g_comp.resize_edge = edge;
                    g_comp.resize_grab_x = g_comp.mx;
                    g_comp.resize_grab_y = g_comp.my;
                    g_comp.resize_orig_x = w->x;
                    g_comp.resize_orig_y = w->y;
                    g_comp.resize_orig_w = w->w;
                    g_comp.resize_orig_h = w->h;
                    g_comp.needs_present = true;
                    continue;
                }

                if (is_titlebar_hit(w, g_comp.mx, g_comp.my)) {
                    int btn = hit_test_titlebar_buttons(w, g_comp.mx, g_comp.my);
                    if (btn >= 0) {
                        g_comp.pressed_btn_window = w;
                        g_comp.pressed_btn_idx = btn;
                        dirty_expand_window(w);
                    } else if (!w->maximized) {
                        g_comp.drag_window = w;
                        g_comp.drag_grab_x = g_comp.mx - (int32_t)w->x;
                        g_comp.drag_grab_y = g_comp.my - (int32_t)w->y;
                    }
                    g_comp.needs_present = true;
                    continue;
                }
            }
        }

        if ((released & 1) && g_comp.pressed_btn_window) {
            crep_window_t* w = g_comp.pressed_btn_window;
            const int btn = g_comp.pressed_btn_idx;
            g_comp.pressed_btn_window = NULL;
            g_comp.pressed_btn_idx = BTN_NONE_IDX;
            dirty_expand_window(w);
            g_comp.needs_present = true;

            const crep_window_t* w_under = find_window_at(g_comp.mx, g_comp.my);
            if (w_under == w && is_titlebar_hit(w, g_comp.mx, g_comp.my) &&
                hit_test_titlebar_buttons(w, g_comp.mx, g_comp.my) == btn) {
                if (btn == BTN_CLOSE_IDX) {
                    if (w->is_wayland) {
                        /* Hoefliche Anfrage: der Client entscheidet (z.B. "Ungespeicherte
                         * Aenderungen?") und zerstoert danach selbst seine Objekte, was
                         * ueber die resource_destroy-Callbacks in wayland_window_teardown()
                         * muendet. */
                        if (w->xdg_toplevel_res) xdg_toplevel_send_close(w->xdg_toplevel_res);
                    }
                } else if (btn == BTN_MAXIMIZE_IDX)
                    window_toggle_maximize(w);
                else if (btn == BTN_MINIMIZE_IDX)
                    window_minimize(w);
            }
            continue;
        }

        if (g_comp.resize_window && (released & 1)) {
            g_comp.resize_window = NULL;
            continue;
        }

        if (g_comp.drag_window && (released & 1)) {
            g_comp.drag_window = NULL;
            continue;
        }

        /* --- Wayland-Pointer: Presses -----------------------------------------
         * Wir sind hier NACH den SSD-Zweigen (Resize/Titelleiste/Buttons haben
         * per `continue` abgebrochen), d.h. der Press gehoert dem Client. */
        if (pressed) seat_pointer_buttons(pressed, ev->buttons);

        const crep_window_t* target = find_window_at(g_comp.mx, g_comp.my);
        if (target && !target->is_wayland) {
            /* vbus-Fenster: alter Weg; Wayland-Fenster: oben erledigt */
            const int32_t lx = g_comp.mx - (int32_t)(target->x + target->content_x);
            const int32_t ly = g_comp.my - (int32_t)(target->y + target->content_y);
            if (lx >= 0 && ly >= 0 && (uint32_t)lx < target->content_w && (uint32_t)ly < target->content_h) {
                vbus_display_input_event_t payload = {
                    .window_id = target->id,
                    .local_x   = lx,
                    .local_y   = ly,
                    .buttons   = ev->buttons,
                    .type      = (uint32_t)ev->type,
                };

                vbus_signal_to(
                    VBUS_IFACE_DISPLAY,
                    VBUS_DISP_INPUT_EVENT,
                    realm_id,
                    target->owner_realm_id,
                    &payload,
                    sizeof(payload)
                );
            }
        }
    }

    if (pending_wl_motion) {
        seat_pointer_motion_delta(rel_dx, rel_dy);
    }

    if (coalesced_win) {
        vbus_signal_to(
            VBUS_IFACE_DISPLAY,
            VBUS_DISP_INPUT_EVENT,
            realm_id,
            coalesced_win->owner_realm_id,
            &coalesced_payload,
            sizeof(coalesced_payload)
        );
    }

    return moved;
}

static int on_mouse_readable(int fd, uint32_t mask, void* data) {
    (void)mask;
    (void)data;

    mice_event events[MOUSE_BUF_SIZE];
    const ssize_t n = read(fd, events, sizeof(events));
    if (n <= 0) return 0;

    const size_t count = (size_t)n / sizeof(mice_event);
    if (process_mouse_events(events, count)) {
        if (g_comp.hw_cursor) {
            fb_cursor_pos_t pos = {.x = g_comp.mx, .y = g_comp.my};
            ioctl(g_comp.fb, FB_IOCTL_CURSOR_MOVE, &pos);
        } else if (!g_comp.cursor_hidden) {
            dirty_expand_cursor(g_comp.prev_mx, g_comp.prev_my);
            dirty_expand_cursor(g_comp.mx, g_comp.my);
            g_comp.needs_present = true;
        }
        g_comp.prev_mx = g_comp.mx;
        g_comp.prev_my = g_comp.my;
    }
    return 0;
}

static int on_kbd_readable(int fd, uint32_t mask, void* data) {
    (void)mask;
    (void)data;

    kbd_event events[KBD_BUF_SIZE];
    const ssize_t n = read(fd, events, sizeof(events));
    if (n <= 0) return 0;

    const size_t count = (size_t)n / sizeof(kbd_event);
    for (size_t i = 0; i < count; i++) {
        seat_keyboard_key(events[i].keycode, events[i].action, events[i].modifiers, events[i].timestamp_ns);
    }
    return 0;
}

/* --- Timing & Setup ------------------------------------------------------- */
inline int64_t now_ns(void) {
    timespec_t ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

bool load_display_config(lua_State* L, const char* path, display_config_t* cfg) {
    if (luaL_dofile(L, path) != LUA_OK) {
        printf("Crepusculum: config error in '%s': %s\n", path, lua_tostring(L, -1));
        lua_pop(L, 1);

        cfg->target_fps = 120;
        cfg->bg_color = 0xFF1A1A24;
        cfg->ssd_titlebar_h = 34;
        cfg->ssd_border_w = 1;
        cfg->ssd_color_titlebar = 0xFF252535;
        cfg->ssd_color_titlebar_inactive = 0xFF1C1C29;
        cfg->ssd_color_border = 0xFF3A3A52;
        cfg->ssd_color_title_fg = 0xFFD0D0E8;
        cfg->ssd_color_btn_close = 0xFFED8796;
        cfg->ssd_color_btn_maximize = 0xFF8EC994;
        cfg->ssd_color_btn_minimize = 0xFFF8D080;
        cfg->ssd_btn_size = 16;
        cfg->ssd_btn_margin = 4;
        cfg->ssd_btn_right_pad = 8;
        cfg->cursor_xcursor_target_size = 24;
        strlcpy(cfg->cursor_xcursor_path, FALLBACK_XCURSOR_PATH, STR_MAX_PATH);
        strlcpy(cfg->compositor_desktop_binary, FALLBACK_DESKTOP_BIN, STR_MAX_PATH);
        return false;
    }

    cfg->target_fps = lua_get_table_int(L, "display", "target_fps", 120);
    cfg->bg_color = (uint32_t)lua_get_table_int(L, "display", "bg_color", 0xFF1A1A24);
    cfg->ssd_titlebar_h = lua_get_table_int(L, "ssd", "titlebar_h", 34);
    cfg->ssd_border_w = lua_get_table_int(L, "ssd", "border_w", 1);
    cfg->ssd_color_titlebar = (uint32_t)lua_get_table_int(L, "ssd", "color_titlebar", 0xFF252535);
    cfg->ssd_color_titlebar_inactive = (uint32_t)lua_get_table_int(L, "ssd", "color_titlebar_inactive", 0xFF1C1C29);
    cfg->ssd_color_border = (uint32_t)lua_get_table_int(L, "ssd", "color_border", 0xFF3A3A52);
    cfg->ssd_color_title_fg = (uint32_t)lua_get_table_int(L, "ssd", "color_title_fg", 0xFFD0D0E8);
    cfg->ssd_color_btn_close = (uint32_t)lua_get_table_int(L, "ssd", "color_btn_close", 0xFFED8796);
    cfg->ssd_color_btn_maximize = (uint32_t)lua_get_table_int(L, "ssd", "color_btn_maximize", 0xFF8EC994);
    cfg->ssd_color_btn_minimize = (uint32_t)lua_get_table_int(L, "ssd", "color_btn_minimize", 0xFFF8D080);
    cfg->ssd_btn_size = (int)lua_get_table_int(L, "ssd", "btn_size", 16);
    cfg->ssd_btn_margin = (int)lua_get_table_int(L, "ssd", "btn_margin", 4);
    cfg->ssd_btn_right_pad = (int)lua_get_table_int(L, "ssd", "btn_right_pad", 8);

    int64_t target_cursor_size = lua_get_table_int(L, "cursor", "xcursor_target_size", 24);
    cfg->cursor_xcursor_target_size = (target_cursor_size > 0) ? (uint32_t)target_cursor_size : 24;

    lua_get_table_string(
        L, "cursor", "xcursor_path", cfg->cursor_xcursor_path, STR_MAX_PATH, FALLBACK_XCURSOR_PATH
    );
    lua_get_table_string(
        L, "compositor", "desktop_binary", cfg->compositor_desktop_binary, STR_MAX_PATH, FALLBACK_DESKTOP_BIN
    );

    return true;
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    CHRONOS_CP_PHASE("display", "start");

    memset(&g_comp, 0, sizeof(g_comp));
    g_comp.next_window_id = 1;
    g_comp.hover_btn_idx = BTN_NONE_IDX;
    g_comp.pressed_btn_idx = BTN_NONE_IDX;

    realm_id = get_realm_id();
    CHRONOS_CP_PHASE("display", "realm_ready");

    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    load_display_config(L, "/etc/crepusculum.lua", &g_comp.display_cfg);
    lua_close(L);

    CHRONOS_CP_PHASE("display", "config_loaded");

    g_comp.fb = open("/dev/fb0", O_RDONLY);
    g_comp.mouse = open("/dev/mice", O_RDONLY);
    g_comp.kbd = open("/dev/kbd", O_RDONLY);
    if (g_comp.kbd < 0) {
        printf("[crep] /dev/kbd not available, starting without a keyboard\n");
    }
    if (g_comp.mouse < 0) {
        printf("[crep] /dev/mice not available, starting without a mouse\n");
    }

    if ((int64_t)g_comp.fb == -1)
        return 1;

    if (ioctl(g_comp.fb, FB_IOCTL_ACQUIRE, NULL) < 0) {
        printf("[crep] FB_IOCTL_ACQUIRE failed (another display master active?)\n");
        return 1;
    }

    CHRONOS_CP_PHASE("display", "devices_opened");

    if (ioctl(g_comp.fb, FB_IOCTL_GET_INFO, &g_comp.info) < 0)
        return 1;

    CHRONOS_CP_PHASE("display", "fb_info_loaded");

    const uint32_t backbuf_size =
        g_comp.info.width *
        g_comp.info.height *
        (uint32_t)sizeof(uint32_t);

    g_comp.backbuf =
        (uint32_t*)mmap(NULL,
                        backbuf_size,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS,
                        -1,
                        0);

    if (g_comp.backbuf == MAP_FAILED)
        return 1;

    CHRONOS_CP_PHASE("display", "backbuffer_ready");

    init_cursor_pixels();

    CHRONOS_CP_PHASE("display", "cursor_initialized");

    fb_clear_t clr = {
        .color = g_comp.display_cfg.bg_color
    };

    ioctl(g_comp.fb, FB_IOCTL_CLEAR, &clr);
    ioctl(g_comp.fb, FB_IOCTL_PRESENT, NULL);

    CHRONOS_CP_PHASE("display", "display_cleared");

    if (vbus_subscribe(VBUS_IFACE_DISPLAY, "") < 0) {
        printf("vbus_subscribe() failed\n");
        return 1;
    }

    CHRONOS_CP_PHASE("display", "vbus_subscribed");

    /* --- Wayland-Setup -----------------------------------------------
     * Laeuft parallel zum bestehenden vbus-Pfad waehrend der Migration:
     * beide Transportwege fuettern dieselbe crep_window_t-Verwaltung. */
    g_comp.wl_display = wl_display_create();
    if (!g_comp.wl_display) {
        printf("wl_display_create() failed\n");
        return 1;
    }
    wl_display_set_default_max_buffer_size(g_comp.wl_display, 256 * 1024);

    if (wl_display_init_shm(g_comp.wl_display) < 0) {
        printf("wl_display_init_shm() failed\n");
        return 1;
    }

    if (!wl_global_create(g_comp.wl_display, &wl_compositor_interface, 4, NULL, wl_compositor_bind)) {
        printf("wl_global_create(wl_compositor) failed\n");
        return 1;
    }

    if (!wl_global_create(g_comp.wl_display, &xdg_wm_base_interface, 3, NULL, xdg_wm_base_bind)) {
        printf("wl_global_create(xdg_wm_base) failed\n");
        return 1;
    }

    if (g_comp.kbd >= 0) {
        crep_keyboard_init();
    }

    if (!wl_global_create(g_comp.wl_display, &wl_seat_interface, SEAT_VERSION, NULL, wl_seat_bind)) {
        printf("wl_global_create(wl_seat) failed\n");
        return 1;
    }

    if (!wl_global_create(g_comp.wl_display, &wl_output_interface, OUTPUT_VERSION, NULL, wl_output_bind)) {
        printf("wl_global_create(wl_output) failed\n");
        return 1;
    }

    if (wl_display_add_socket(g_comp.wl_display, WAYLAND_SOCKET_PATH) != 0) {
        printf("wl_display_add_socket() failed\n");
        return 1;
    }

    if (!crep_dmabuf_init(g_comp.wl_display)) {
        printf("[crep] dmabuf not available, SHM only\n");
    }

    if (!crep_pointer_protocols_init(g_comp.wl_display)) {
        printf("crep_pointer_protocols_init() failed\n");
        return 1;
    }

    if (!crep_layer_shell_init(g_comp.wl_display)) {
        printf("crep_layer_shell_init() failed\n");
        return 1;
    }

    if (!crep_foreign_toplevel_init(g_comp.wl_display)) {
        printf("crep_foreign_toplevel_init() failed\n");
        return 1;
    }

    g_comp.wl_loop = wl_display_get_event_loop(g_comp.wl_display);
    g_comp.wl_fd = wl_event_loop_get_fd(g_comp.wl_loop);

    wl_event_loop_add_fd(g_comp.wl_loop, g_comp.mouse, WL_EVENT_READABLE, on_mouse_readable, NULL);
    g_comp.fb_source = wl_event_loop_add_fd(g_comp.wl_loop, g_comp.fb, 0, on_fb_writable, NULL);

    if (g_comp.kbd >= 0) {
        wl_event_loop_add_fd(g_comp.wl_loop, g_comp.kbd, WL_EVENT_READABLE, on_kbd_readable, NULL);
    }

    CHRONOS_CP_PHASE("display", "wayland_ready");

    g_comp.mx = g_comp.info.width / 2;
    g_comp.my = g_comp.info.height / 2;
    g_comp.prev_mx = g_comp.mx;
    g_comp.prev_my = g_comp.my;

    init_hw_cursor();

    const char* desktop_argv[] = {
        g_comp.display_cfg.compositor_desktop_binary,
        NULL
    };

    const char* desktop_envp[] = {
        "PATH=/bin",
        "HOME=/home/vespera",
        "TERM=tty0",
        "WAYLAND_DISPLAY=" WAYLAND_SOCKET_PATH,
        NULL
    };

    const int app_log =
        open("/var/log/desktop.log",
             O_WRONLY | O_CREAT | O_TRUNC,
             0644);

    CHRONOS_CP_PHASE("display", "desktop_log_ready");

    printf("chdir: %d\n", chdir("/bin"));

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (app_log >= 0) {
        posix_spawn_file_actions_adddup2(&fa, app_log, STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&fa, app_log, STDERR_FILENO);
        posix_spawn_file_actions_addclose(&fa, app_log);
    }

    pid_t desktop_pid = -1;
    const int spawn_err = posix_spawn(
        &desktop_pid,
        g_comp.display_cfg.compositor_desktop_binary,
        app_log >= 0 ? &fa : NULL,
        NULL,
        (char* const*)desktop_argv,
        (char* const*)desktop_envp
    );

    posix_spawn_file_actions_destroy(&fa);
    if (app_log >= 0) close(app_log);

    if (spawn_err == 0 && desktop_pid > 0) {
        g_comp.desktop_realm_id = (RealmID)desktop_pid;
        g_comp.desktop_spawned = true;
        printf("[crep] Desktop '%s' gespawnt (pid=%ld)\n",
               g_comp.display_cfg.compositor_desktop_binary, (long)desktop_pid);

        CHRONOS_CP_PHASE("display", "desktop_spawned");
    } else {
        printf("[crep] Spawning desktop '%s' failed (err=%d)\n",
               g_comp.display_cfg.compositor_desktop_binary, spawn_err);

        CHRONOS_CP_PHASE("display", "desktop_spawn_failed");
    }

    //ves_mutex_init(&g_mouse_ring.mtx);

    CHRONOS_CP_PHASE("display", "mouse_ring_ready");
    CHRONOS_CP_PHASE("display", "mouse_thread_started");

    dirty_reset();
    dirty_expand(
        0,
        0,
        (int32_t)g_comp.info.width,
        (int32_t)g_comp.info.height);

    composite_frame();

    CHRONOS_CP_PHASE("display", "first_composite_done");

    CHRONOS_CP_PHASE("display", "enter_main_loop");

    CHRONOS_SUMMARY();
    while (true) {
        const int timeout_ms = -1;

        CHRONOS_CP_PHASE("crep.loop", "wl_dispatch_begin");
        wl_event_loop_dispatch(g_comp.wl_loop, timeout_ms);
        CHRONOS_CP_PHASE("crep.loop", "wl_dispatch_end");

        xdg_wm_base_ping_tick();
        seat_pointer_refocus();

        if (g_comp.needs_present && !g_comp.flip_in_flight) {
            CHRONOS_CP_PHASE("crep.loop", "composite_begin");
            composite_frame();
            CHRONOS_CP_PHASE("crep.loop", "composite_end");
        }

        if (!g_comp.flip_in_flight && !g_comp.needs_present) {
            wayland_send_frame_callbacks();
        }

        wl_display_flush_clients(g_comp.wl_display);
    }

    return 0;
}
