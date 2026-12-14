// crepusculum_foreign_toplevel.c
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

#include "crepusculum_foreign_toplevel.h"

#include <stdio.h>
#include <stdlib.h>
#include <wayland-protocols/wlr-foreign-toplevel-management-unstable-v1-server-protocol.h>
#include <wayland-protocols/xdg-shell-server-protocol.h>
#include <wayland-server-core.h>

#include "crepusculum.h"

#define FOREIGN_TOPLEVEL_VERSION 3

typedef struct foreign_mgr {
    struct wl_resource* res;
    bool stopped;
    struct wl_list link;
} foreign_mgr_t;

typedef struct foreign_handle {
    struct wl_resource* res;
    crep_window_t* window;
    uint32_t window_id;
    struct wl_list link;
} foreign_handle_t;

static struct wl_list g_managers = { .prev = &g_managers, .next = &g_managers };
static struct wl_list g_handles  = { .prev = &g_handles,  .next = &g_handles  };

static crep_window_t* handle_live_window(const foreign_handle_t* h) {
    if (!h || !h->window) return NULL;
    if (!h->window->active || h->window->id != h->window_id || h->window->is_layer_surface) {
        return NULL;
    }
    return h->window;
}

static bool window_is_trackable_toplevel(const crep_window_t* w) {
    return w && w->active && w->is_wayland && !w->is_layer_surface && w->xdg_toplevel_res != NULL;
}

static void handle_send_state(struct wl_resource* res, const crep_window_t* w) {
    struct wl_array states;
    wl_array_init(&states);

    if (w->maximized) {
        uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
        if (s) *s = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED;
    }
    if (w->minimized) {
        uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
        if (s) *s = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED;
    }
    if (w == g_comp.focused_window) {
        uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
        if (s) *s = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED;
    }
    if (w->fullscreen &&
        wl_resource_get_version(res) >= ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN_SINCE_VERSION) {
        uint32_t* s = wl_array_add(&states, sizeof(uint32_t));
        if (s) *s = ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN;
    }

    zwlr_foreign_toplevel_handle_v1_send_state(res, &states);
    wl_array_release(&states);
}

/* --- zwlr_foreign_toplevel_handle_v1 requests ------------------------------- */

static void handle_set_maximized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (w && !w->maximized) window_toggle_maximize(w);
}

static void handle_unset_maximized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (w && w->maximized) window_toggle_maximize(w);
}

static void handle_set_minimized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (w && !w->minimized) window_minimize(w);
}

static void handle_unset_minimized(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (w && w->minimized) window_restore(w);
}

static void handle_activate(
    struct wl_client* client, struct wl_resource* resource, struct wl_resource* seat
) {
    (void)client; (void)seat;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (!w) return;
    if (w->minimized) window_restore(w);
    window_set_focus(w);
}

static void handle_close(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (w && w->xdg_toplevel_res) {
        xdg_toplevel_send_close(w->xdg_toplevel_res);
    }
}

static void handle_set_rectangle(
    struct wl_client* client, struct wl_resource* resource,
    struct wl_resource* surface, int32_t x, int32_t y, int32_t width, int32_t height
) {
    (void)client; (void)resource; (void)surface; (void)x; (void)y;
    if (width < 0 || height < 0) {
        wl_resource_post_error(
            resource, ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_ERROR_INVALID_RECTANGLE,
            "negative rectangle dimensions"
        );
    }
}

static void handle_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void handle_set_fullscreen(
    struct wl_client* client, struct wl_resource* resource, struct wl_resource* output
) {
    (void)client; (void)output;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (w) window_set_fullscreen(w, true);
}

static void handle_unset_fullscreen(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    crep_window_t* w = handle_live_window(wl_resource_get_user_data(resource));
    if (w) window_set_fullscreen(w, false);
}

static const struct zwlr_foreign_toplevel_handle_v1_interface handle_impl = {
    .set_maximized = handle_set_maximized,
    .unset_maximized = handle_unset_maximized,
    .set_minimized = handle_set_minimized,
    .unset_minimized = handle_unset_minimized,
    .activate = handle_activate,
    .close = handle_close,
    .set_rectangle = handle_set_rectangle,
    .destroy = handle_destroy,
    .set_fullscreen = handle_set_fullscreen,
    .unset_fullscreen = handle_unset_fullscreen,
};

static void handle_resource_destroy(struct wl_resource* resource) {
    foreign_handle_t* h = wl_resource_get_user_data(resource);
    if (!h) return;
    wl_list_remove(&h->link);
    free(h);
}

static void create_handle_for_manager(foreign_mgr_t* mgr, crep_window_t* w) {
    if (!mgr || mgr->stopped || !mgr->res || !window_is_trackable_toplevel(w)) return;

    struct wl_client* client = wl_resource_get_client(mgr->res);
    const int ver = wl_resource_get_version(mgr->res);

    struct wl_resource* res = wl_resource_create(client, &zwlr_foreign_toplevel_handle_v1_interface, ver, 0);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }

    foreign_handle_t* h = malloc(sizeof(*h));
    if (!h) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }

    h->res = res;
    h->window = w;
    h->window_id = w->id;
    wl_list_insert(g_handles.prev, &h->link);
    wl_resource_set_implementation(res, &handle_impl, h, handle_resource_destroy);

    zwlr_foreign_toplevel_manager_v1_send_toplevel(mgr->res, res);
    zwlr_foreign_toplevel_handle_v1_send_title(res, w->title);
    zwlr_foreign_toplevel_handle_v1_send_app_id(res, w->owner);
    handle_send_state(res, w);
    zwlr_foreign_toplevel_handle_v1_send_done(res);
}

/* --- Public notifications from compositor ----------------------------------- */

void foreign_toplevel_notify_created(crep_window_t* w) {
    if (!window_is_trackable_toplevel(w)) return;
    foreign_mgr_t* mgr;
    wl_list_for_each(mgr, &g_managers, link) {
        create_handle_for_manager(mgr, w);
    }
}

void foreign_toplevel_notify_title(crep_window_t* w) {
    if (!window_is_trackable_toplevel(w)) return;
    foreign_handle_t* h;
    wl_list_for_each(h, &g_handles, link) {
        if (h->window == w && h->window_id == w->id && h->res) {
            zwlr_foreign_toplevel_handle_v1_send_title(h->res, w->title);
            zwlr_foreign_toplevel_handle_v1_send_done(h->res);
        }
    }
}

void foreign_toplevel_notify_app_id(crep_window_t* w) {
    if (!window_is_trackable_toplevel(w)) return;
    foreign_handle_t* h;
    wl_list_for_each(h, &g_handles, link) {
        if (h->window == w && h->window_id == w->id && h->res) {
            zwlr_foreign_toplevel_handle_v1_send_app_id(h->res, w->owner);
            zwlr_foreign_toplevel_handle_v1_send_done(h->res);
        }
    }
}

void foreign_toplevel_notify_state(crep_window_t* w) {
    if (!window_is_trackable_toplevel(w)) return;
    foreign_handle_t* h;
    wl_list_for_each(h, &g_handles, link) {
        if (h->window == w && h->window_id == w->id && h->res) {
            handle_send_state(h->res, w);
            zwlr_foreign_toplevel_handle_v1_send_done(h->res);
        }
    }
}

void foreign_toplevel_notify_closed(crep_window_t* w) {
    if (!w) return;
    foreign_handle_t* h;
    wl_list_for_each(h, &g_handles, link) {
        if (h->window == w && h->window_id == w->id && h->res) {
            h->window = NULL;
            h->window_id = 0;
            zwlr_foreign_toplevel_handle_v1_send_closed(h->res);
        }
    }
}

/* --- zwlr_foreign_toplevel_manager_v1 --------------------------------------- */

static void manager_stop(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    foreign_mgr_t* mgr = wl_resource_get_user_data(resource);
    if (mgr) mgr->stopped = true;
    zwlr_foreign_toplevel_manager_v1_send_finished(resource);
    wl_resource_destroy(resource);
}

static const struct zwlr_foreign_toplevel_manager_v1_interface manager_impl = {
    .stop = manager_stop,
};

static void manager_resource_destroy(struct wl_resource* resource) {
    foreign_mgr_t* mgr = wl_resource_get_user_data(resource);
    if (!mgr) return;
    wl_list_remove(&mgr->link);
    free(mgr);
}

static void foreign_toplevel_manager_bind(
    struct wl_client* client, void* data, uint32_t version, uint32_t id
) {
    (void)data;
    struct wl_resource* res = wl_resource_create(
        client, &zwlr_foreign_toplevel_manager_v1_interface, (int)version, id
    );
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }

    foreign_mgr_t* mgr = malloc(sizeof(*mgr));
    if (!mgr) {
        wl_resource_destroy(res);
        wl_client_post_no_memory(client);
        return;
    }

    mgr->res = res;
    mgr->stopped = false;
    wl_list_insert(g_managers.prev, &mgr->link);
    wl_resource_set_implementation(res, &manager_impl, mgr, manager_resource_destroy);

    /* Announce all currently mapped toplevel windows to the newly bound manager. */
    for (int zi = 0; zi < g_comp.z_count; zi++) {
        crep_window_t* w = &g_comp.windows[g_comp.z_order[zi]];
        if (window_is_trackable_toplevel(w)) {
            create_handle_for_manager(mgr, w);
        }
    }
}

bool crep_foreign_toplevel_init(struct wl_display* display) {
    if (!wl_global_create(
            display, &zwlr_foreign_toplevel_manager_v1_interface,
            FOREIGN_TOPLEVEL_VERSION, NULL, foreign_toplevel_manager_bind)) {
        printf("[crep] wl_global_create(zwlr_foreign_toplevel_manager_v1) failed\n");
        return false;
    }
    return true;
}
