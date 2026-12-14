// crepusculum.h
// VesperaOS - operating system for the x86_64 architecture
//
// Copyright (c) 2026 Linus Genz <linuslinuxgenz@gmail.com>
//
// Created by Linus Genz on 28.09.26.
//
// This file is part of VesperaOS.
//
// VesperaOS is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// VesperaOS is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with VesperaOS. If not, see <https://www.gnu.org/licenses/>.
#ifndef VESPERAOS_CREPUSCULUM_H
#define VESPERAOS_CREPUSCULUM_H

#include <stdint.h>
#include <stdbool.h>
#include <realm.h>
#include <crepusculum_protocol.h>
#include <wayland-server-core.h>

#include "vespera/dev/ioctl_framebuffer.h"

#define STR_MAX_PATH 256
#define STR_MAX_SHM 64
#define STR_MAX_TITLE 64
#define STR_MAX_OWNER 64

#define MAX_WINDOWS 64

typedef struct rect {
    uint32_t x, y, w, h;
} rect_t;

typedef enum {
    CREP_LAYER_BACKGROUND = 0,
    CREP_LAYER_BOTTOM     = 1,
    CREP_LAYER_NORMAL     = 2,
    CREP_LAYER_TOP        = 3,
    CREP_LAYER_FULLSCREEN = 4,
    CREP_LAYER_OVERLAY    = 5,
} crep_layer_t;

typedef struct crep_region_box {
    bool has_region; /* false = entire surface */
    bool empty;
    int32_t x0, y0, x1, y1;
} crep_region_box_t;

typedef struct crep_layer_state {
    uint32_t layer;                  /* ZWLR_LAYER_SHELL_V1_LAYER_* */
    uint32_t anchor;                 /* ZWLR_LAYER_SURFACE_V1_ANCHOR_* bitmask */
    int32_t  exclusive_zone;         /* >0 reserve, 0 avoid struts, -1 ignore struts */
    uint32_t exclusive_edge;         /* v5 explicit edge, or 0 for auto */
    int32_t  margin_top;
    int32_t  margin_right;
    int32_t  margin_bottom;
    int32_t  margin_left;
    uint32_t desired_w;
    uint32_t desired_h;
    uint32_t keyboard_interactivity; /* NONE=0, EXCLUSIVE=1, ON_DEMAND=2 */
} crep_layer_state_t;

typedef struct crep_window {
    uint32_t id;
    bool in_use;
    bool active;
    bool dirty;
    bool fullscreen;
    bool maximized;
    bool minimized;
    bool has_alpha; /* buffer format carries alpha channel (ARGB8888 / ABGR8888) */

    char owner[STR_MAX_OWNER];
    char title[STR_MAX_TITLE];
    RealmID owner_realm_id;
    uint64_t create_serial;

    int sync_shm;
    int fb_shm;
    char sync_shm_name[STR_MAX_SHM];
    char fb_shm_name[STR_MAX_SHM];

    crep_sync_t* sync;
    uint32_t* pixels;
    uint32_t mapped_fb_size;
    uint32_t pixels_w, pixels_h; /* actual allocated dimensions of w->pixels */

    uint32_t x, y, w, h;
    uint32_t content_x, content_y;
    uint32_t content_w, content_h;
    uint32_t flags;

    // Decoration bounding boxes
    rect_t btn_close;
    rect_t btn_maximize;
    rect_t btn_minimize;

    // Saved geometry for un-maximizing
    uint32_t saved_x, saved_y, saved_w, saved_h;
    uint32_t saved_content_w, saved_content_h;

    // Wayland backing (parallel zum vbus/SHM-Weg waehrend der Migration).
    // is_wayland unterscheidet, welcher Pfad fuer dieses Fenster gilt.
    bool is_wayland;
    struct wl_resource* wl_surface_res;
    struct wl_resource* xdg_surface_res;
    struct wl_resource* xdg_toplevel_res;
    struct wl_resource* wl_buffer_res;   /* zuletzt attachter, noch nicht committeter Buffer */
    bool wl_buffer_attached;             /* true wenn seit letztem commit wl_surface.attach aufgerufen wurde */
    struct wl_shm_buffer* held_shm_buf;  /* zero-copy referenzierter wl_shm_buffer */
    struct wl_resource* held_buffer_res; /* zugehoerige wl_buffer Resource (NULL falls zerstoert) */
    struct wl_listener held_buffer_destroy_listener;
    uint32_t configure_serial;
    bool configure_acked;
    bool wants_close; /* xdg_toplevel.close angefordert, wartet auf Client-Reaktion */
    bool has_buffer;  /* Client hat mindestens einen echten Buffer committed */
    uint32_t last_cfg_w, last_cfg_h; /* zuletzt vorgeschlagene Content-Groesse (0 = Client waehlt) */

    /* Input region (double-buffered via wl_surface.set_input_region + commit) */
    crep_region_box_t input_region;
    crep_region_box_t pending_input_region;
    bool pending_input_region_dirty;

    /* zwlr_layer_shell_v1 state */
    bool is_layer_surface;
    struct wl_resource* layer_surface_res;
    crep_layer_state_t layer_current;
    crep_layer_state_t layer_pending;
    bool layer_configured;
    bool layer_has_pending_state;
    uint32_t layer_last_cfg_w, layer_last_cfg_h;

    struct wl_list frame_pending;
    struct wl_list frame_committed;
} crep_window_t;

typedef struct {
    int target_fps;
    uint32_t bg_color;

    int ssd_titlebar_h;
    int ssd_border_w;
    uint32_t ssd_color_titlebar;
    uint32_t ssd_color_titlebar_inactive;
    uint32_t ssd_color_border;
    uint32_t ssd_color_title_fg;

    char cursor_xcursor_path[STR_MAX_PATH];
    uint32_t cursor_xcursor_target_size;

    uint32_t ssd_color_btn_close;
    uint32_t ssd_color_btn_maximize;
    uint32_t ssd_color_btn_minimize;
    int ssd_btn_size;
    int ssd_btn_margin;
    int ssd_btn_right_pad;

    char compositor_desktop_binary[STR_MAX_PATH];
} display_config_t;

typedef enum {
    RESIZE_NONE = 0,
    RESIZE_S, RESIZE_E, RESIZE_W,
    RESIZE_SE, RESIZE_SW,
} resize_edge_t;

typedef struct compositor_state {
    int fb;
    int mouse;
    struct wl_event_source* fb_source;
    fb_info_t info;
    display_config_t display_cfg;

    crep_window_t windows[MAX_WINDOWS];
    uint32_t window_count;
    uint32_t next_window_id;

    int32_t mx, my;
    int32_t prev_mx, prev_my; /* cursor position from last composite, for dirty erase */
    bool hw_cursor;
    bool cursor_hidden;
    uint8_t last_buttons;

    int kbd;
    crep_window_t* kbd_focus;
    uint32_t kbd_focus_id;

    bool needs_present;
    bool flip_in_flight;
    bool direct_blit_disabled; /* true falls FB_IOCTL_BLIT_DIRECT -EUNSUPPORTED liefert */

    /* Accumulated dirty region; expanded by events, reset after each composite.
     * x1 < x0 (INT32_MIN / INT32_MAX) indicates the region is empty. */
    struct {
        int32_t x0, y0, x1, y1;
    } dirty_region;

    crep_window_t* drag_window;
    int32_t drag_grab_x, drag_grab_y;

    crep_window_t* resize_window;
    resize_edge_t resize_edge;
    int32_t resize_grab_x, resize_grab_y;
    uint32_t resize_orig_x, resize_orig_y;
    uint32_t resize_orig_w, resize_orig_h;

    crep_window_t* hover_btn_window;
    int hover_btn_idx;
    crep_window_t* pressed_btn_window;
    int pressed_btn_idx;

    struct {
        uint32_t top, bottom, left, right;
    } struts;

    RealmID desktop_realm_id;
    bool desktop_spawned;

    uint32_t* backbuf;

    crep_window_t* focused_window;
    int z_order[MAX_WINDOWS];
    int z_count;

    struct wl_display* wl_display;
    struct wl_event_loop* wl_loop;
    int wl_fd;
    uint32_t next_configure_serial;

    /* --- wl_seat / wl_pointer -------------------------------------------
     * Pointer-Fokus folgt der Maus und ist unabhaengig vom Tastatur-/
     * Aktivierungsfokus (focused_window). */
    crep_window_t* ptr_focus;      /* Fenster, das aktuell enter bekommen hat (oder NULL) */
    uint32_t ptr_focus_id;         /* Fenster-ID zum Zeitpunkt des enter -- schuetzt vor Slot-Recycling */
    uint8_t ptr_buttons_down;      /* an den Client weitergereichte, aktuell gehaltene Tasten (Bitmaske) */
    uint32_t next_input_serial;
} compositor_state_t;

int64_t now_ns(void);

extern compositor_state_t g_comp;

void dirty_expand_window(const crep_window_t* w);
void dirty_expand_content(const crep_window_t* w);

int window_alloc_shm(crep_window_t* w);

void window_toggle_maximize(crep_window_t* w);

void window_minimize(crep_window_t* w);

void window_restore(crep_window_t* w);

void window_set_fullscreen(crep_window_t* w, bool fullscreen);

void window_reapply_maximized_bounds(void);

void window_place_initial(crep_window_t* w);

void wayland_window_teardown(crep_window_t* w);

void window_set_focus(crep_window_t* w);

void window_cycle_focus(void);

crep_layer_t window_effective_layer(const crep_window_t* w);

bool window_has_ssd(const crep_window_t* w);

bool window_point_in_input_region(const crep_window_t* w, int32_t x, int32_t y);

crep_window_t* alloc_window_slot(void);

crep_window_t* find_window_at(int32_t x, int32_t y);

int window_resize_shm(crep_window_t* w);

void window_free_shm(crep_window_t* w);

resize_edge_t hit_test_resize_edge(const crep_window_t* w, int32_t mx, int32_t my);

void z_add(int slot);

void z_remove(int slot);

void z_reposition(int slot);

int w_slot(const crep_window_t* w);

void compositor_set_cursor_visible(bool visible);

void compositor_warp_cursor(int32_t x, int32_t y);

void compositor_emit_super_pressed(void);

#endif //VESPERAOS_CREPUSCULUM_H
