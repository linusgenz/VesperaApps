// crepusculum_layer_shell.c
// VesperaOS - operating system for the x86_64 architecture
//
// Copyright (c) 2026 Linus Genz <linuslinuxgenz@gmail.com>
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

#include "crepusculum_layer_shell.h"

#include <stdio.h>
#include <string.h>
#include <wayland-protocols/wlr-layer-shell-unstable-v1-server-protocol.h>
#include <wayland-server-core.h>

#include "crepusculum.h"
#include "crepusculum_wayland.h"

#define LAYER_SHELL_VERSION 5

#define ANCHOR_TOP    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP
#define ANCHOR_BOTTOM ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
#define ANCHOR_LEFT   ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT
#define ANCHOR_RIGHT  ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT

#define ANCHOR_HORIZ (ANCHOR_LEFT | ANCHOR_RIGHT)
#define ANCHOR_VERT  (ANCHOR_TOP | ANCHOR_BOTTOM)

static uint32_t deduce_exclusive_edge(const crep_layer_state_t* st) {
    const uint32_t a = st->anchor;
    if (st->exclusive_edge != 0 && (st->exclusive_edge & a) == st->exclusive_edge) {
        return st->exclusive_edge;
    }

    /* Exclusive zone is meaningful when anchored to a single edge or to one
     * edge plus both perpendicular edges (e.g. TOP | LEFT | RIGHT). */
    const bool t = (a & ANCHOR_TOP) != 0;
    const bool b = (a & ANCHOR_BOTTOM) != 0;
    const bool l = (a & ANCHOR_LEFT) != 0;
    const bool r = (a & ANCHOR_RIGHT) != 0;

    if (t && !b && (!l == !r)) return ANCHOR_TOP;
    if (b && !t && (!l == !r)) return ANCHOR_BOTTOM;
    if (l && !r && (!t == !b)) return ANCHOR_LEFT;
    if (r && !l && (!t == !b)) return ANCHOR_RIGHT;
    return 0;
}

static void place_layer_surface(
    crep_window_t* w,
    int32_t bx, int32_t by, int32_t bw, int32_t bh,
    uint32_t* out_cfg_w, uint32_t* out_cfg_h
) {
    const crep_layer_state_t* st = &w->layer_current;
    const uint32_t a = st->anchor;

    int32_t avail_x = bx;
    int32_t avail_y = by;
    int32_t avail_w = bw;
    int32_t avail_h = bh;

    if (a & ANCHOR_LEFT) {
        avail_x += st->margin_left;
        avail_w -= st->margin_left;
    }
    if (a & ANCHOR_RIGHT) {
        avail_w -= st->margin_right;
    }
    if (a & ANCHOR_TOP) {
        avail_y += st->margin_top;
        avail_h -= st->margin_top;
    }
    if (a & ANCHOR_BOTTOM) {
        avail_h -= st->margin_bottom;
    }

    if (avail_w < 1) avail_w = 1;
    if (avail_h < 1) avail_h = 1;

    uint32_t cfg_w = st->desired_w;
    uint32_t cfg_h = st->desired_h;
    if (cfg_w == 0) cfg_w = (uint32_t)avail_w;
    if (cfg_h == 0) cfg_h = (uint32_t)avail_h;

    /* Use actual committed buffer dimensions if mapped and client sent a
     * non-zero buffer, falling back to configured dimensions before first commit. */
    const uint32_t eff_w = (w->has_buffer && w->content_w > 0) ? w->content_w : cfg_w;
    const uint32_t eff_h = (w->has_buffer && w->content_h > 0) ? w->content_h : cfg_h;

    int32_t x;
    if ((a & ANCHOR_HORIZ) == ANCHOR_HORIZ) {
        x = avail_x + (avail_w - (int32_t)eff_w) / 2;
    } else if (a & ANCHOR_LEFT) {
        x = avail_x;
    } else if (a & ANCHOR_RIGHT) {
        x = avail_x + avail_w - (int32_t)eff_w;
    } else {
        x = avail_x + (avail_w - (int32_t)eff_w) / 2;
    }

    int32_t y;
    if ((a & ANCHOR_VERT) == ANCHOR_VERT) {
        y = avail_y + (avail_h - (int32_t)eff_h) / 2;
    } else if (a & ANCHOR_TOP) {
        y = avail_y;
    } else if (a & ANCHOR_BOTTOM) {
        y = avail_y + avail_h - (int32_t)eff_h;
    } else {
        y = avail_y + (avail_h - (int32_t)eff_h) / 2;
    }

    if (x < 0) x = 0;
    if (y < 0) y = 0;

    if (w->active && ((uint32_t)x != w->x || (uint32_t)y != w->y)) {
        dirty_expand_window(w);
        w->x = (uint32_t)x;
        w->y = (uint32_t)y;
        dirty_expand_window(w);
        g_comp.needs_present = true;
    } else {
        w->x = (uint32_t)x;
        w->y = (uint32_t)y;
    }

    w->content_x = 0;
    w->content_y = 0;
    if (!w->has_buffer) {
        w->content_w = cfg_w;
        w->content_h = cfg_h;
        w->w = cfg_w;
        w->h = cfg_h;
    }

    *out_cfg_w = cfg_w;
    *out_cfg_h = cfg_h;
}

static void maybe_send_layer_configure(crep_window_t* w, uint32_t cfg_w, uint32_t cfg_h) {
    if (!w->layer_surface_res) return;
    if (w->configure_serial == 0 || cfg_w != w->layer_last_cfg_w || cfg_h != w->layer_last_cfg_h) {
        w->layer_last_cfg_w = cfg_w;
        w->layer_last_cfg_h = cfg_h;
        w->configure_serial = ++g_comp.next_configure_serial;
        zwlr_layer_surface_v1_send_configure(w->layer_surface_res, w->configure_serial, cfg_w, cfg_h);
    }
}

void layer_shell_arrange(void) {
    const int32_t sw = (int32_t)g_comp.info.width;
    const int32_t sh = (int32_t)g_comp.info.height;

    int32_t ux = 0, uy = 0, uw = sw, uh = sh;
    uint32_t strut_top = 0, strut_bottom = 0, strut_left = 0, strut_right = 0;

    /* Pass 1: Exclusive-zone surfaces reserve edges and shrink usable area. */
    for (int i = 0; i < MAX_WINDOWS; i++) {
        crep_window_t* w = &g_comp.windows[i];
        if (!w->in_use || !w->is_layer_surface || !w->layer_surface_res || !w->layer_configured) continue;
        if (w->layer_current.exclusive_zone <= 0) continue;

        uint32_t cfg_w = 0, cfg_h = 0;
        place_layer_surface(w, ux, uy, uw, uh, &cfg_w, &cfg_h);
        maybe_send_layer_configure(w, cfg_w, cfg_h);

        const uint32_t edge = deduce_exclusive_edge(&w->layer_current);
        const int32_t ez = w->layer_current.exclusive_zone;
        if (edge == ANCHOR_TOP) {
            const int32_t reserve = ez + w->layer_current.margin_top;
            if (reserve > 0 && reserve < uh) {
                uy += reserve;
                uh -= reserve;
                strut_top += (uint32_t)reserve;
            }
        } else if (edge == ANCHOR_BOTTOM) {
            const int32_t reserve = ez + w->layer_current.margin_bottom;
            if (reserve > 0 && reserve < uh) {
                uh -= reserve;
                strut_bottom += (uint32_t)reserve;
            }
        } else if (edge == ANCHOR_LEFT) {
            const int32_t reserve = ez + w->layer_current.margin_left;
            if (reserve > 0 && reserve < uw) {
                ux += reserve;
                uw -= reserve;
                strut_left += (uint32_t)reserve;
            }
        } else if (edge == ANCHOR_RIGHT) {
            const int32_t reserve = ez + w->layer_current.margin_right;
            if (reserve > 0 && reserve < uw) {
                uw -= reserve;
                strut_right += (uint32_t)reserve;
            }
        }
    }

    /* Pass 2: Non-exclusive surfaces (zone == -1 uses full screen, 0 uses usable area). */
    for (int i = 0; i < MAX_WINDOWS; i++) {
        crep_window_t* w = &g_comp.windows[i];
        if (!w->in_use || !w->is_layer_surface || !w->layer_surface_res || !w->layer_configured) continue;
        if (w->layer_current.exclusive_zone > 0) continue;

        const bool full = (w->layer_current.exclusive_zone < 0);
        uint32_t cfg_w = 0, cfg_h = 0;
        place_layer_surface(
            w,
            full ? 0 : ux,
            full ? 0 : uy,
            full ? sw : uw,
            full ? sh : uh,
            &cfg_w,
            &cfg_h
        );
        maybe_send_layer_configure(w, cfg_w, cfg_h);
    }

    const bool struts_changed =
        g_comp.struts.top != strut_top ||
        g_comp.struts.bottom != strut_bottom ||
        g_comp.struts.left != strut_left ||
        g_comp.struts.right != strut_right;

    if (struts_changed) {
        g_comp.struts.top = strut_top;
        g_comp.struts.bottom = strut_bottom;
        g_comp.struts.left = strut_left;
        g_comp.struts.right = strut_right;
        window_reapply_maximized_bounds();
    }
}

crep_window_t* layer_shell_find_exclusive_kbd_surface(void) {
    /* Scan z_order top-down so OVERLAY takes priority over TOP. */
    for (int zi = g_comp.z_count - 1; zi >= 0; zi--) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (!w->active || !w->is_layer_surface) continue;
        const uint32_t layer = w->layer_current.layer;
        if (layer != ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY &&
            layer != ZWLR_LAYER_SHELL_V1_LAYER_TOP) {
            continue;
        }
        if (w->layer_current.keyboard_interactivity ==
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
            return w;
        }
    }
    return NULL;
}

void layer_shell_update_keyboard_focus(void) {
    crep_window_t* excl = layer_shell_find_exclusive_kbd_surface();
    if (excl) {
        kbd_set_focus(excl);
    } else if (g_comp.kbd_focus && g_comp.kbd_focus->is_layer_surface &&
               g_comp.kbd_focus->layer_current.keyboard_interactivity ==
                   ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
        if (g_comp.focused_window && g_comp.focused_window->active && !g_comp.focused_window->minimized) {
            kbd_set_focus(g_comp.focused_window);
        } else {
            kbd_clear_focus();
        }
    } else if (!g_comp.kbd_focus && g_comp.focused_window &&
               g_comp.focused_window->active && !g_comp.focused_window->minimized) {
        kbd_set_focus(g_comp.focused_window);
    }
}

bool layer_shell_handle_commit(crep_window_t* w, bool has_new_buffer, bool null_buffer_attached) {
    if (!w || !w->is_layer_surface || !w->layer_surface_res) return false;

    /* Attaching a NULL buffer unmaps a layer surface (returns it to initial state). */
    if (null_buffer_attached) {
        if (w->active) {
            dirty_expand_window(w);
            wayland_window_release_held_buffer(w, true);
            ptr_window_gone(w);
            kbd_window_gone(w);
            z_remove(w_slot(w));
            if (g_comp.window_count > 0) g_comp.window_count--;
            w->active = false;
            g_comp.needs_present = true;
        }
        w->has_buffer = false;
        w->layer_configured = false;
        w->configure_acked = false;
        w->configure_serial = 0;
        w->layer_last_cfg_w = 0;
        w->layer_last_cfg_h = 0;
        layer_shell_arrange();
        layer_shell_update_keyboard_focus();
        return false;
    }

    /* Spec: client must not attach a buffer prior to the first configure. */
    if (!w->layer_configured && has_new_buffer) {
        wl_resource_post_error(
            w->layer_surface_res,
            ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SURFACE_STATE,
            "buffer attached before initial layer_surface.configure"
        );
        return false;
    }

    if (!w->layer_configured || w->layer_has_pending_state) {
        const crep_layer_state_t* p = &w->layer_pending;

        if (p->desired_w == 0 && (p->anchor & ANCHOR_HORIZ) != ANCHOR_HORIZ) {
            wl_resource_post_error(
                w->layer_surface_res,
                ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                "width 0 requires both LEFT and RIGHT anchors"
            );
            return false;
        }
        if (p->desired_h == 0 && (p->anchor & ANCHOR_VERT) != ANCHOR_VERT) {
            wl_resource_post_error(
                w->layer_surface_res,
                ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_SIZE,
                "height 0 requires both TOP and BOTTOM anchors"
            );
            return false;
        }
        if (p->exclusive_edge != 0 && (p->exclusive_edge & p->anchor) != p->exclusive_edge) {
            wl_resource_post_error(
                w->layer_surface_res,
                ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE,
                "exclusive edge must be anchored"
            );
            return false;
        }

        const bool layer_changed = (w->layer_current.layer != p->layer);
        w->layer_current = *p;
        w->layer_has_pending_state = false;
        w->layer_configured = true;

        if (layer_changed && w->active) {
            dirty_expand_window(w);
            z_reposition(w_slot(w));
            g_comp.needs_present = true;
        }

        layer_shell_arrange();
        if (w->active) {
            layer_shell_update_keyboard_focus();
        }
    }

    return true;
}

/* --- zwlr_layer_surface_v1 requests ----------------------------------------- */

static void layer_surface_set_size(
    struct wl_client* client, struct wl_resource* resource, uint32_t width, uint32_t height
) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    w->layer_pending.desired_w = width;
    w->layer_pending.desired_h = height;
    w->layer_has_pending_state = true;
}

static void layer_surface_set_anchor(struct wl_client* client, struct wl_resource* resource, uint32_t anchor) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    if (!zwlr_layer_surface_v1_anchor_is_valid(anchor, (uint32_t)wl_resource_get_version(resource))) {
        wl_resource_post_error(resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_ANCHOR, "invalid anchor bitmask");
        return;
    }
    w->layer_pending.anchor = anchor;
    w->layer_has_pending_state = true;
}

static void layer_surface_set_exclusive_zone(struct wl_client* client, struct wl_resource* resource, int32_t zone) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    w->layer_pending.exclusive_zone = zone;
    w->layer_has_pending_state = true;
}

static void layer_surface_set_margin(
    struct wl_client* client, struct wl_resource* resource,
    int32_t top, int32_t right, int32_t bottom, int32_t left
) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    w->layer_pending.margin_top = top;
    w->layer_pending.margin_right = right;
    w->layer_pending.margin_bottom = bottom;
    w->layer_pending.margin_left = left;
    w->layer_has_pending_state = true;
}

static void layer_surface_set_keyboard_interactivity(
    struct wl_client* client, struct wl_resource* resource, uint32_t keyboard_interactivity
) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    if (!zwlr_layer_surface_v1_keyboard_interactivity_is_valid(
            keyboard_interactivity, (uint32_t)wl_resource_get_version(resource))) {
        wl_resource_post_error(
            resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_KEYBOARD_INTERACTIVITY,
            "invalid keyboard interactivity"
        );
        return;
    }
    w->layer_pending.keyboard_interactivity = keyboard_interactivity;
    w->layer_has_pending_state = true;
}

static void layer_surface_get_popup(
    struct wl_client* client, struct wl_resource* resource, struct wl_resource* popup
) {
    (void)client; (void)resource; (void)popup;
}

static void layer_surface_ack_configure(struct wl_client* client, struct wl_resource* resource, uint32_t serial) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    if (serial > w->configure_serial) return;
    w->configure_acked = true;
}

static void layer_surface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void layer_surface_set_layer(struct wl_client* client, struct wl_resource* resource, uint32_t layer) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    if (!zwlr_layer_shell_v1_layer_is_valid(layer, (uint32_t)wl_resource_get_version(resource))) {
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "invalid layer");
        return;
    }
    w->layer_pending.layer = layer;
    w->layer_has_pending_state = true;
}

static void layer_surface_set_exclusive_edge(struct wl_client* client, struct wl_resource* resource, uint32_t edge) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    if (edge != 0 && edge != ANCHOR_TOP && edge != ANCHOR_BOTTOM &&
        edge != ANCHOR_LEFT && edge != ANCHOR_RIGHT) {
        wl_resource_post_error(
            resource, ZWLR_LAYER_SURFACE_V1_ERROR_INVALID_EXCLUSIVE_EDGE, "invalid exclusive edge"
        );
        return;
    }
    w->layer_pending.exclusive_edge = edge;
    w->layer_has_pending_state = true;
}

static const struct zwlr_layer_surface_v1_interface layer_surface_impl = {
    .set_size = layer_surface_set_size,
    .set_anchor = layer_surface_set_anchor,
    .set_exclusive_zone = layer_surface_set_exclusive_zone,
    .set_margin = layer_surface_set_margin,
    .set_keyboard_interactivity = layer_surface_set_keyboard_interactivity,
    .get_popup = layer_surface_get_popup,
    .ack_configure = layer_surface_ack_configure,
    .destroy = layer_surface_destroy,
    .set_layer = layer_surface_set_layer,
    .set_exclusive_edge = layer_surface_set_exclusive_edge,
};

static void layer_surface_resource_destroy(struct wl_resource* resource) {
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    w->layer_surface_res = NULL;
    if (w->in_use) wayland_window_teardown(w);
}

/* --- zwlr_layer_shell_v1 requests ------------------------------------------- */

static void layer_shell_get_layer_surface(
    struct wl_client* client, struct wl_resource* resource,
    uint32_t id, struct wl_resource* surface, struct wl_resource* output,
    uint32_t layer, const char* namespace_str
) {
    (void)output;

    if (!zwlr_layer_shell_v1_layer_is_valid(layer, (uint32_t)wl_resource_get_version(resource))) {
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_INVALID_LAYER, "invalid layer");
        return;
    }

    if (wl_resource_get_user_data(surface) != NULL) {
        wl_resource_post_error(resource, ZWLR_LAYER_SHELL_V1_ERROR_ROLE, "wl_surface already has a role");
        return;
    }

    crep_window_t* w = alloc_window_slot();
    if (!w) {
        wl_resource_post_no_memory(resource);
        return;
    }

    w->id = g_comp.next_window_id++;
    w->is_wayland = true;
    w->is_layer_surface = true;
    w->owner_realm_id = 0;
    if (namespace_str) {
        strlcpy(w->owner, namespace_str, STR_MAX_OWNER);
    }

    wl_list_init(&w->frame_pending);
    wl_list_init(&w->frame_committed);
    wl_list_init(&w->held_buffer_destroy_listener.link);

    w->layer_pending.layer = layer;
    w->layer_current.layer = layer;
    w->layer_has_pending_state = true;

    struct wl_resource* ls_res = wl_resource_create(
        client, &zwlr_layer_surface_v1_interface, wl_resource_get_version(resource), id
    );
    if (!ls_res) {
        w->in_use = false;
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(ls_res, &layer_surface_impl, w, layer_surface_resource_destroy);

    w->wl_surface_res = surface;
    w->layer_surface_res = ls_res;
    wl_resource_set_user_data(surface, w);

    /* Placeholder 1x1 SHM backing so dmabuf commit fallback has a valid fb_shm. */
    w->content_w = 1;
    w->content_h = 1;
    w->w = 1;
    w->h = 1;
    w->content_x = 0;
    w->content_y = 0;

    snprintf(w->sync_shm_name, STR_MAX_SHM, "/crep_wl_sync_%u", w->id);
    snprintf(w->fb_shm_name, STR_MAX_SHM, "/crep_wl_fb_%u", w->id);
    if (window_alloc_shm(w) < 0) {
        wl_resource_set_user_data(surface, NULL);
        wl_resource_set_user_data(ls_res, NULL);
        w->in_use = false;
        wl_resource_post_no_memory(resource);
        return;
    }
}

static void layer_shell_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct zwlr_layer_shell_v1_interface layer_shell_impl = {
    .get_layer_surface = layer_shell_get_layer_surface,
    .destroy = layer_shell_destroy,
};

static void layer_shell_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource* res = wl_resource_create(client, &zwlr_layer_shell_v1_interface, (int)version, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &layer_shell_impl, NULL, NULL);
}

bool crep_layer_shell_init(struct wl_display* display) {
    if (!wl_global_create(display, &zwlr_layer_shell_v1_interface, LAYER_SHELL_VERSION, NULL, layer_shell_bind)) {
        printf("[crep] wl_global_create(zwlr_layer_shell_v1) failed\n");
        return false;
    }
    return true;
}
