// crepusculum_xdg_shell.c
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


#include "crepusculum.h"
#include "crepusculum_foreign_toplevel.h"
#include "string.h"
#include "wayland-server-core.h"
#include "stdio.h"
#include "wayland-protocols/xdg-shell-client-protocol.h"
#include "wayland-protocols/xdg-shell-server-protocol.h"

#define XDG_PING_INTERVAL_NS (5LL * 1000000000LL)
#define XDG_PING_TIMEOUT_NS  (10LL * 1000000000LL)

typedef struct {
    struct wl_resource* res;
    uint32_t ping_serial;
    int64_t ping_sent_ns;
    bool ping_pending;
    bool unresponsive;
} xdg_wm_base_state_t;

static xdg_wm_base_state_t g_wm_bases[MAX_WINDOWS];

static void xdg_toplevel_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void xdg_toplevel_iface_set_title(struct wl_client* client, struct wl_resource* resource, const char* title) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    strlcpy(w->title, title, STR_MAX_TITLE);
    foreign_toplevel_notify_title(w);
    dirty_expand_window(w); /* Titelleiste zeigt den Titel -- neu zeichnen */
    g_comp.needs_present = true;
}

static void xdg_toplevel_iface_set_app_id(struct wl_client* client, struct wl_resource* resource, const char* app_id) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    strlcpy(w->owner, app_id, STR_MAX_OWNER);
    foreign_toplevel_notify_app_id(w);
}

static void xdg_toplevel_iface_set_parent(struct wl_client* client, struct wl_resource* resource,
                                           struct wl_resource* parent) {
    (void)client; (void)resource; (void)parent;
}

static void xdg_toplevel_iface_show_window_menu(struct wl_client* client, struct wl_resource* resource,
                                                 struct wl_resource* seat, uint32_t serial, int32_t x, int32_t y) {
    (void)client; (void)resource; (void)seat; (void)serial; (void)x; (void)y;
}

static void xdg_toplevel_iface_move(struct wl_client* client, struct wl_resource* resource,
                                     struct wl_resource* seat, uint32_t serial) {
    (void)client; (void)seat; (void)serial;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w || w->maximized || w->fullscreen) return;
    /* Analog zum bestehenden SSD-Drag-Pfad in process_mouse(): Grab an
     * aktueller Mausposition beginnen. Client hat i.d.R. selbst gerade
     * einen Button-Press-Serial dafuer -- wir nutzen einfach die aktuelle
     * Mausposition, da unser Compositor (anders als bei CSD) den Drag
     * ueber die von uns gezeichnete Titelleiste sowieso selbst erkennt.
     * xdg_toplevel.move() ist fuer den Fall relevant, dass ein Client OHNE
     * unsere SSD eigene Drag-Bereiche anbietet. */
    g_comp.drag_window = w;
    g_comp.drag_grab_x = g_comp.mx - (int32_t)w->x;
    g_comp.drag_grab_y = g_comp.my - (int32_t)w->y;
}

static resize_edge_t xdg_edges_to_resize_edge(uint32_t edges) {
    /* xdg_toplevel_resize_edge Bitmasken: top=1, bottom=2, left=4, right=8 */
    const bool top = edges & 1, bottom = edges & 2, left = edges & 4, right = edges & 8;
    if (bottom && right) return RESIZE_SE;
    if (bottom && left) return RESIZE_SW;
    if (bottom) return RESIZE_S;
    if (right) return RESIZE_E;
    if (left) return RESIZE_W;
    (void)top; /* kein RESIZE_N/RESIZE_NE/RESIZE_NW in diesem Compositor bisher */
    return RESIZE_NONE;
}

static void xdg_toplevel_iface_resize(struct wl_client* client, struct wl_resource* resource,
                                       struct wl_resource* seat, uint32_t serial, uint32_t edges) {
    (void)client; (void)seat; (void)serial;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w || w->maximized || w->fullscreen) return;

    const resize_edge_t edge = xdg_edges_to_resize_edge(edges);
    if (edge == RESIZE_NONE) return;

    g_comp.resize_window = w;
    g_comp.resize_edge = edge;
    g_comp.resize_grab_x = g_comp.mx;
    g_comp.resize_grab_y = g_comp.my;
    g_comp.resize_orig_x = w->x;
    g_comp.resize_orig_y = w->y;
    g_comp.resize_orig_w = w->w;
    g_comp.resize_orig_h = w->h;
}

static void xdg_toplevel_iface_set_max_size(struct wl_client* client, struct wl_resource* resource,
                                             int32_t width, int32_t height) {
    (void)client; (void)resource; (void)width; (void)height;
}

static void xdg_toplevel_iface_set_min_size(struct wl_client* client, struct wl_resource* resource,
                                             int32_t width, int32_t height) {
    (void)client; (void)resource; (void)width; (void)height;
}

static void xdg_toplevel_iface_set_maximized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (w && !w->maximized) window_toggle_maximize(w);
}

static void xdg_toplevel_iface_unset_maximized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (w && w->maximized) window_toggle_maximize(w);
}

static void xdg_toplevel_iface_set_fullscreen(struct wl_client* client, struct wl_resource* resource,
                                               struct wl_resource* output) {
    (void)client; (void)output;
    printf("xdg_toplevel_iface_set_fullscreen called\n");
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (w) window_set_fullscreen(w, true);
}

static void xdg_toplevel_iface_unset_fullscreen(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (w) window_set_fullscreen(w, false);
}

static void xdg_toplevel_iface_set_minimized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (w) window_minimize(w);
}

static const struct xdg_toplevel_interface xdg_toplevel_impl = {
    .destroy = xdg_toplevel_iface_destroy,
    .set_parent = xdg_toplevel_iface_set_parent,
    .set_title = xdg_toplevel_iface_set_title,
    .set_app_id = xdg_toplevel_iface_set_app_id,
    .show_window_menu = xdg_toplevel_iface_show_window_menu,
    .move = xdg_toplevel_iface_move,
    .resize = xdg_toplevel_iface_resize,
    .set_max_size = xdg_toplevel_iface_set_max_size,
    .set_min_size = xdg_toplevel_iface_set_min_size,
    .set_maximized = xdg_toplevel_iface_set_maximized,
    .unset_maximized = xdg_toplevel_iface_unset_maximized,
    .set_fullscreen = xdg_toplevel_iface_set_fullscreen,
    .unset_fullscreen = xdg_toplevel_iface_unset_fullscreen,
    .set_minimized = xdg_toplevel_iface_set_minimized,
};

static void xdg_toplevel_resource_destroy(struct wl_resource* resource) {
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    w->xdg_toplevel_res = NULL;
    /* Toplevel weg (Client-seitig destroyed) -- Fenster schliessen, sofern
     * die wl_surface nicht schon vorher weg war (dann waere w bereits tot). */
    if (w->in_use) wayland_window_teardown(w);
}

/* --- Wayland: xdg_surface ---------------------------------------------------
 * Der Punkt, an dem aus einer "geparkten" wl_surface ein echtes crep_window_t
 * wird -- analog zu handle_create_window() im vbus-Pfad. */

static void xdg_surface_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void xdg_surface_iface_get_toplevel(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return; /* sollte nicht passieren, xdg_surface hat immer ein w */

    struct wl_resource* toplevel_res = wl_resource_create(
        client, &xdg_toplevel_interface, wl_resource_get_version(resource), id
    );
    if (!toplevel_res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(toplevel_res, &xdg_toplevel_impl, w, xdg_toplevel_resource_destroy);
    w->xdg_toplevel_res = toplevel_res;

    /* Fenstergroesse: width=0/height=0 -- floating, Client waehlt selbst
     * (kein Tiling-Vorschlag). Passt zum bestehenden Verhalten bei
     * VBUS_DISP_CREATE_WINDOW ohne width/height (siehe handle_create_window). */
    struct wl_array states;
    wl_array_init(&states);
    xdg_toplevel_send_configure(toplevel_res, 0, 0, &states);
    wl_array_release(&states);

    w->configure_serial = ++g_comp.next_configure_serial;
    w->configure_acked = false;
    xdg_surface_send_configure(w->xdg_surface_res, w->configure_serial);
}

static void xdg_surface_iface_get_popup(struct wl_client* client, struct wl_resource* resource,
                                         uint32_t id, struct wl_resource* parent, struct wl_resource* positioner) {
    (void)client; (void)resource; (void)id; (void)parent; (void)positioner;
    /* Popups (Menues, Tooltips) folgen in einem spaeteren Schritt. */
}

static void xdg_surface_iface_set_window_geometry(struct wl_client* client, struct wl_resource* resource,
                                                   int32_t x, int32_t y, int32_t w_, int32_t h_) {
    (void)client; (void)resource; (void)x; (void)y; (void)w_; (void)h_;
    /* Wir rechnen bisher mit dem vollen Buffer als Content -- window_geometry
     * (Client-seitige Schatten/Puffer-Raender ausblenden) folgt bei Bedarf. */
}

static void xdg_surface_iface_ack_configure(struct wl_client* client, struct wl_resource* resource, uint32_t serial) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    /* Der Client darf ein aelteres Configure acken, falls wir inzwischen ein
     * neueres geschickt haben (z.B. Fokus-Configure direkt nach dem ersten).
     * Nur Serials, die wir NIE gesendet haben (serial > configure_serial),
     * sind ungueltig. */
    if (serial > w->configure_serial) return;

    const bool first_ack = !w->configure_acked;
    w->configure_acked = true;

    if (first_ack) {
        /* Jetzt erst wird das Fenster in die normale Fensterverwaltung
         * eingehaengt -- vorher hatte es keine Groesse/SHM-Backing und
         * durfte laut Protokoll ohnehin noch nicht sichtbar sein. */
        z_add(w_slot(w));
        w->active = true;
        g_comp.window_count++;
        window_set_focus(w);
        foreign_toplevel_notify_created(w);
    }
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = xdg_surface_iface_destroy,
    .get_toplevel = xdg_surface_iface_get_toplevel,
    .get_popup = xdg_surface_iface_get_popup,
    .set_window_geometry = xdg_surface_iface_set_window_geometry,
    .ack_configure = xdg_surface_iface_ack_configure,
};

static void xdg_surface_resource_destroy(struct wl_resource* resource) {
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    w->xdg_surface_res = NULL;
}

/* --- Wayland: xdg_wm_base ---------------------------------------------------- */

static void xdg_wm_base_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void xdg_wm_base_iface_create_positioner(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    (void)client; (void)resource; (void)id;
}

static void xdg_wm_base_iface_get_xdg_surface(struct wl_client* client, struct wl_resource* resource,
                                               uint32_t id, struct wl_resource* surface) {
    if (wl_resource_get_user_data(surface) != NULL) {
        wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE, "wl_surface already has a role");
        return;
    }

    /* Hier entsteht der crep_window_t-Slot: eine wl_surface allein reicht
     * im vbus-Modell nicht (dort kommt der Slot erst mit CREATE_WINDOW),
     * bei xdg-shell ist get_xdg_surface der fruehestmoegliche Zeitpunkt,
     * an dem wir wissen "das wird ein echtes Fenster". */
    crep_window_t* w = alloc_window_slot();
    if (!w) {
        wl_resource_post_no_memory(resource);
        return;
    }

    w->id = g_comp.next_window_id++;
    w->is_wayland = true;
    w->owner_realm_id = 0;
    wl_list_init(&w->frame_pending);
    wl_list_init(&w->frame_committed);
    wl_list_init(&w->held_buffer_destroy_listener.link);

    struct wl_resource* xdg_surface_res = wl_resource_create(
        client, &xdg_surface_interface, wl_resource_get_version(resource), id
    );
    if (!xdg_surface_res) {
        w->in_use = false;
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(xdg_surface_res, &xdg_surface_impl, w, xdg_surface_resource_destroy);

    w->wl_surface_res = surface;
    w->xdg_surface_res = xdg_surface_res;

    /* wl_surface-Resource nachtraeglich mit dem Fenster verknuepfen: sie
     * wurde in compositor_create_surface() ohne user_data angelegt (Surface
     * war da noch "geparkt", siehe Kommentar dort). */
    wl_resource_set_user_data(surface, w);

    /* Platzhaltergroesse bis zum ersten commit mit echtem Buffer, damit
     * dirty_expand_window() etc. nicht mit 0x0 rechnen. Wird in
     * wl_surface_iface_commit() beim ersten Buffer ueberschrieben. */
    w->content_w = 1;
    w->content_h = 1;
    w->w = 1 + (uint32_t)(g_comp.display_cfg.ssd_border_w * 2);
    w->h = 1 + (uint32_t)(g_comp.display_cfg.ssd_titlebar_h + g_comp.display_cfg.ssd_border_w);
    w->content_x = (uint32_t)g_comp.display_cfg.ssd_border_w;
    w->content_y = (uint32_t)g_comp.display_cfg.ssd_titlebar_h;
    w->x = 0;
    w->y = 0;

    snprintf(w->sync_shm_name, STR_MAX_SHM, "/crep_wl_sync_%u", w->id);
    snprintf(w->fb_shm_name, STR_MAX_SHM, "/crep_wl_fb_%u", w->id);
    if (window_alloc_shm(w) < 0) {
        wl_resource_post_no_memory(resource);
        wl_resource_set_user_data(surface, NULL);
        wl_resource_set_user_data(xdg_surface_res, NULL);
        w->in_use = false;
        return;
    }

    /* w->active bleibt bewusst false bis zum ersten ack_configure (siehe
     * xdg_surface_iface_ack_configure) -- vorher ist das Fenster laut
     * Protokoll noch nicht "gemappt" und soll weder compositen noch
     * Input erhalten. */
}

/* --- Wayland: xdg-wm-base --- */

static void xdg_wm_base_iface_pong(struct wl_client* client, struct wl_resource* resource, uint32_t serial) {
    (void)client;
    xdg_wm_base_state_t* st = wl_resource_get_user_data(resource);
    if (!st || !st->ping_pending || serial != st->ping_serial) return;

    st->ping_pending = false;
    if (st->unresponsive) {
        st->unresponsive = false;
        printf("[crep] xdg: Client reagiert wieder (wm_base %p)\n", (void*)resource);
    }
}

static const struct xdg_wm_base_interface xdg_wm_base_impl = {
    .destroy = xdg_wm_base_iface_destroy,
    .create_positioner = xdg_wm_base_iface_create_positioner,
    .get_xdg_surface = xdg_wm_base_iface_get_xdg_surface,
    .pong = xdg_wm_base_iface_pong,
};

static void xdg_wm_base_resource_destroy(struct wl_resource* resource) {
    xdg_wm_base_state_t* st = wl_resource_get_user_data(resource);
    if (st) memset(st, 0, sizeof(*st));
}

void xdg_wm_base_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    (void)data;

    xdg_wm_base_state_t* st = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (!g_wm_bases[i].res) {
            st = &g_wm_bases[i];
            break;
        }
    }
    if (!st) {
        wl_client_post_no_memory(client);
        return;
    }

    struct wl_resource* resource = wl_resource_create(client, &xdg_wm_base_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }

    memset(st, 0, sizeof(*st));
    st->res = resource;
    st->ping_sent_ns = now_ns(); /* erster Ping erst nach einem Intervall */

    wl_resource_set_implementation(resource, &xdg_wm_base_impl, st, xdg_wm_base_resource_destroy);
}

void xdg_wm_base_ping_tick(void) {
    const int64_t now = now_ns();

    for (int i = 0; i < MAX_WINDOWS; i++) {
        xdg_wm_base_state_t* st = &g_wm_bases[i];
        if (!st->res) continue;

        if (st->ping_pending) {
            if (!st->unresponsive && now - st->ping_sent_ns >= XDG_PING_TIMEOUT_NS) {
                st->unresponsive = true;
                printf("[crep] xdg: Client antwortet nicht auf ping (wm_base %p)\n", (void*)st->res);
            }
            continue;
        }

        if (now - st->ping_sent_ns >= XDG_PING_INTERVAL_NS) {
            st->ping_serial = wl_display_next_serial(g_comp.wl_display);
            st->ping_sent_ns = now;
            st->ping_pending = true;
            xdg_wm_base_send_ping(st->res, st->ping_serial);
        }
    }
}