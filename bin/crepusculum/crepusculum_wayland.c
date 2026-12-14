// crepusculum_wayland.c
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
#include "crepusculum_wayland.h"
#include "crepusculum_layer_shell.h"
#include "string.h"
#include "wayland-client-protocol.h"
#include "wayland-server-protocol-core.h"
#include "wayland-server-core.h"
#include "wayland-protocols/linux-dmabuf-v1-server-protocol.h"
#include <wayland-protocols/relative-pointer-unstable-v1-server-protocol.h>
#include <wayland-protocols/pointer-constraints-unstable-v1-server-protocol.h>
#include "libdrm/drm_fourcc.h"
#include "stdio.h"
#include "unistd.h"
#include "fcntl.h"
#include "sys/mman.h"
#include "sys/shm.h"
#include "sys/stat.h"
#include "dma-buf.h"
#include "errno.h"
#include <immintrin.h>
#include <vespera/dev/kbd.h>

#include "chronos.h"

static void ptr_constraints_commit_surface(struct wl_resource* surface_res);
static void ptr_constraints_surface_destroyed(struct wl_resource* surface_res);

#define WL_BTN_LEFT   0x110
#define WL_BTN_RIGHT  0x111
#define WL_BTN_MIDDLE 0x112

typedef struct frame_cb {
    struct wl_resource* res;
    struct wl_list link;
} frame_cb_t;

static void frame_cb_resource_destroy(struct wl_resource* resource) {
    frame_cb_t* fc = wl_resource_get_user_data(resource);
    wl_list_remove(&fc->link);
    free(fc);
}

void wayland_frame_callbacks_detach(crep_window_t* w) {
    frame_cb_t *fc, *tmp;

    wl_list_for_each_safe(fc, tmp, &w->frame_pending, link) {
        wl_list_remove(&fc->link);
        wl_list_init(&fc->link);
    }
    wl_list_for_each_safe(fc, tmp, &w->frame_committed, link) {
        wl_list_remove(&fc->link);
        wl_list_init(&fc->link);
    }
}

void wayland_send_frame_callbacks(void) {
    const uint32_t t = (uint32_t)(now_ns() / 1000000);

    for (int i = 0; i < MAX_WINDOWS; i++) {
        crep_window_t* w = &g_comp.windows[i];
        if (!w->active || !w->is_wayland || w->minimized) continue;

        frame_cb_t *fc, *tmp;
        wl_list_for_each_safe(fc, tmp, &w->frame_committed, link) {
            wl_callback_send_done(fc->res, t);
            wl_resource_destroy(fc->res); /* entfernt fc aus der Liste und gibt es frei */
        }
    }
}

static void wl_surface_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static crep_region_box_t region_copy_from_resource(struct wl_resource* region_res);

static void wl_surface_iface_attach(struct wl_client* client, struct wl_resource* resource,
                                     struct wl_resource* buffer, int32_t x, int32_t y) {
    (void)client; (void)x; (void)y;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return; /* Surface noch nicht in ein Fenster verwandelt */
    w->wl_buffer_res = buffer; /* wirkt erst beim naechsten commit, wie im Protokoll gefordert */
    w->wl_buffer_attached = true;
}

static void wl_surface_iface_damage(struct wl_client* client, struct wl_resource* resource,
                                     int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
    /* Wir kopieren beim commit ohnehin den ganzen Buffer (siehe unten) --
     * eine feingranulare Damage-Region lohnt sich erst, wenn die Blit-Kosten
     * tatsaechlich relevant werden. */
}

static void wl_surface_iface_frame(struct wl_client* client, struct wl_resource* resource, uint32_t callback_id) {
    crep_window_t* w = wl_resource_get_user_data(resource);

    struct wl_resource* cb = wl_resource_create(client, &wl_callback_interface, 1, callback_id);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }

    if (!w) {
        wl_callback_send_done(cb, (uint32_t)(now_ns() / 1000000));
        wl_resource_destroy(cb);
        return;
    }

    frame_cb_t* fc = malloc(sizeof(*fc));
    if (!fc) {
        wl_resource_destroy(cb);
        wl_client_post_no_memory(client);
        return;
    }
    fc->res = cb;
    wl_list_insert(w->frame_pending.prev, &fc->link);
    wl_resource_set_implementation(cb, NULL, fc, frame_cb_resource_destroy);
}

static void wl_surface_iface_set_opaque_region(struct wl_client* client, struct wl_resource* resource,
                                                struct wl_resource* region) {
    (void)client; (void)resource; (void)region;
}

static void wl_surface_iface_set_input_region(struct wl_client* client, struct wl_resource* resource,
                                               struct wl_resource* region) {
    (void)client;
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    w->pending_input_region = region_copy_from_resource(region);
    w->pending_input_region_dirty = true;
}

#define DMABUF_MAX_PLANES 4
typedef struct dmabuf_buffer {
    int32_t width, height;
    uint32_t format, flags;
    uint32_t plane_mask;
    int fd[DMABUF_MAX_PLANES];
    uint32_t offset[DMABUF_MAX_PLANES];
    uint32_t stride[DMABUF_MAX_PLANES];
    uint64_t modifier;
    void* map;          /* gecachtes mmap von fd[0] (NULL = nicht gemappt) */
    size_t map_len;     /* Laenge des Mappings: offset[0] + stride[0] * height */
} dmabuf_buffer_t;

static bool dmabuf_commit_copy(crep_window_t* w, const dmabuf_buffer_t* db, uint32_t buf_id) {
    const uint32_t stride = db->stride[0];

    if (!db->map) return false;

    struct dma_buf_sync sync_start = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
    if (ioctl(db->fd[0], DMA_BUF_IOCTL_SYNC, &sync_start) != 0) {
        printf("dmabuf SYNC_START failed fd=%d errno=%d\n", db->fd[0], errno);
        return false;
    }

    const uint8_t* base = (const uint8_t*)db->map + db->offset[0];

    /*{
        static uint32_t commit_no = 0;
        commit_no++;
        printf("[buf] commit=%u wl_buf_id=%u db=%p fd=%d fmt=%08x mod=%016llx stride=%u off=%u size=%ux%u\n",
               commit_no, buf_id, (const void*)db, db->fd[0], db->format,
               (unsigned long long)db->modifier, stride, db->offset[0],
               w->content_w, w->content_h);
    }*/

    const bool swap_rb = (db->format == DRM_FORMAT_ABGR8888 || db->format == DRM_FORMAT_XBGR8888);
    const size_t row_bytes = (size_t)w->content_w * sizeof(uint32_t);

    if (!swap_rb && stride == row_bytes) {
        memcpy(w->pixels, base, row_bytes * (size_t)w->content_h);
    } else if (!swap_rb) {
        for (uint32_t row = 0; row < w->content_h; row++) {
            const uint32_t* src_row = (const uint32_t*)(base + (size_t)row * stride);
            uint32_t* dst_row = &w->pixels[row * w->content_w];
            memcpy(dst_row, src_row, row_bytes);
        }
    } else {
        for (uint32_t row = 0; row < w->content_h; row++) {
            const uint32_t* restrict src_row = (const uint32_t*)(base + (size_t)row * stride);
            uint32_t* restrict dst_row = &w->pixels[row * w->content_w];
            for (uint32_t col = 0; col < w->content_w; col++) {
                const uint32_t px = src_row[col];
                dst_row[col] = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) | ((px & 0x000000FFu) << 16);
            }
        }
    }

    // TODO
    struct dma_buf_sync sync_end = { .flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
    ioctl(db->fd[0], DMA_BUF_IOCTL_SYNC, &sync_end);

    return true;
}


const dmabuf_buffer_t* dmabuf_buffer_from_resource(struct wl_resource* buffer_res);

static void held_buffer_destroy_cb(struct wl_listener* listener, void* data) {
    (void)data;
    crep_window_t* w = wl_container_of(listener, w, held_buffer_destroy_listener);
    wl_list_remove(&w->held_buffer_destroy_listener.link);
    wl_list_init(&w->held_buffer_destroy_listener.link);
    w->held_buffer_res = NULL;
    /* held_shm_buf stays alive via wl_shm_buffer_ref() until next commit or teardown. */
}

void wayland_window_release_held_buffer(crep_window_t* w, bool send_release) {
    if (!w) return;
    if (w->held_buffer_res) {
        struct wl_resource* res = w->held_buffer_res;
        wl_list_remove(&w->held_buffer_destroy_listener.link);
        wl_list_init(&w->held_buffer_destroy_listener.link);
        w->held_buffer_res = NULL;
        if (send_release) {
            wl_buffer_send_release(res);
        }
    }
    if (w->held_shm_buf) {
        wl_shm_buffer_unref(w->held_shm_buf);
        w->held_shm_buf = NULL;
    }
}

static void wl_surface_iface_commit(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    ptr_constraints_commit_surface(resource);
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return;
    wl_list_insert_list(w->frame_committed.prev, &w->frame_pending);
    wl_list_init(&w->frame_pending);

    if (w->pending_input_region_dirty) {
        w->input_region = w->pending_input_region;
        w->pending_input_region_dirty = false;
    }

    const bool had_attach = w->wl_buffer_attached;
    w->wl_buffer_attached = false;

    if (w->is_layer_surface) {
        if (!layer_shell_handle_commit(w, w->wl_buffer_res != NULL, had_attach && w->wl_buffer_res == NULL)) {
            return;
        }
    }

    if (!w->configure_acked) return;
    if (!w->wl_buffer_res) return;

    struct wl_resource* new_buf_res = w->wl_buffer_res;
    struct wl_shm_buffer* shm_buf = wl_shm_buffer_get(new_buf_res);
    const dmabuf_buffer_t* dmabuf = shm_buf ? NULL : dmabuf_buffer_from_resource(new_buf_res);

    if (!shm_buf && !dmabuf) {
        wl_buffer_send_release(new_buf_res);
        w->wl_buffer_res = NULL;
        return;
    }

    const int32_t bw = shm_buf ? wl_shm_buffer_get_width(shm_buf)  : dmabuf->width;
    const int32_t bh = shm_buf ? wl_shm_buffer_get_height(shm_buf) : dmabuf->height;
    const int32_t stride = shm_buf ? wl_shm_buffer_get_stride(shm_buf) : (int32_t)dmabuf->stride[0];

    if (bw <= 0 || bh <= 0 || stride <= 0) {
        wl_buffer_send_release(new_buf_res);
        w->wl_buffer_res = NULL;
        return;
    }

    bool shm_zero_copy = false;
    if (shm_buf) {
        const uint32_t fmt = wl_shm_buffer_get_format(shm_buf);
        w->has_alpha = (fmt == WL_SHM_FORMAT_ARGB8888);
        if ((fmt == WL_SHM_FORMAT_ARGB8888 || fmt == WL_SHM_FORMAT_XRGB8888) &&
            (stride % 4) == 0 && (stride / 4) >= bw) {
            shm_zero_copy = true;
        }
    } else {
        w->has_alpha = (dmabuf->format == DRM_FORMAT_ARGB8888 || dmabuf->format == DRM_FORMAT_ABGR8888);
    }

    const bool size_changed = ((uint32_t)bw != w->content_w || (uint32_t)bh != w->content_h);
    if (size_changed) {
        dirty_expand_window(w);
        w->content_w = (uint32_t)bw;
        w->content_h = (uint32_t)bh;
        if (!window_has_ssd(w)) {
            w->content_x = 0;
            w->content_y = 0;
            w->w = w->content_w;
            w->h = w->content_h;
        } else {
            w->w = w->content_w + (uint32_t)(g_comp.display_cfg.ssd_border_w * 2);
            w->h = w->content_h + (uint32_t)(g_comp.display_cfg.ssd_titlebar_h + g_comp.display_cfg.ssd_border_w);
        }
    }

    CHRONOS_CP_PHASE("crep.commit", "buf_copy_begin");
    if (shm_zero_copy) {
        if (new_buf_res != w->held_buffer_res || shm_buf != w->held_shm_buf) {
            /* Ref new buffer first before releasing the previous one. */
            wl_shm_buffer_ref(shm_buf);
            wayland_window_release_held_buffer(w, true);
            w->held_shm_buf = shm_buf;
            w->held_buffer_res = new_buf_res;
            w->held_buffer_destroy_listener.notify = held_buffer_destroy_cb;
            wl_resource_add_destroy_listener(new_buf_res, &w->held_buffer_destroy_listener);
        }
        w->wl_buffer_res = NULL;
        if (size_changed) dirty_expand_window(w);
    } else {
        wayland_window_release_held_buffer(w, true);

        const uint32_t expected_fb_size = w->content_w * w->content_h * CREP_BPP;
        if (size_changed || !w->pixels || w->pixels == MAP_FAILED ||
            w->mapped_fb_size != expected_fb_size ||
            w->pixels_w != w->content_w || w->pixels_h != w->content_h) {
            if (window_resize_shm(w) < 0 || !w->pixels || w->pixels == MAP_FAILED) {
                printf("[crep] wayland: window_resize_shm fehlgeschlagen (%dx%d)\n", bw, bh);
                wl_buffer_send_release(new_buf_res);
                w->wl_buffer_res = NULL;
                return;
            }
        }
        if (size_changed) dirty_expand_window(w);

        if (shm_buf) {
            wl_shm_buffer_begin_access(shm_buf);
            const uint8_t* src = (const uint8_t*)wl_shm_buffer_get_data(shm_buf);
            for (uint32_t row = 0; row < w->content_h; row++) {
                memcpy(&w->pixels[row * w->content_w],
                       src + (size_t)row * (size_t)stride,
                       (size_t)w->content_w * sizeof(uint32_t));
            }
            wl_shm_buffer_end_access(shm_buf);
        } else {
            const uint32_t buf_id = wl_resource_get_id(new_buf_res);
            if (!dmabuf_commit_copy(w, dmabuf, buf_id)) {
                printf("[crep] wayland: dmabuf_commit_copy fehlgeschlagen (%dx%d)\n", bw, bh);
                wl_buffer_send_release(new_buf_res);
                w->wl_buffer_res = NULL;
                return;
            }
        }

        wl_buffer_send_release(new_buf_res);
        w->wl_buffer_res = NULL;
    }
    CHRONOS_CP_PHASE("crep.commit", "buf_copy_end");

    const bool first_commit = !w->has_buffer;
    w->has_buffer = true;
    w->dirty = true;

    if (w->is_layer_surface) {
        if (!w->active) {
            w->active = true;
            z_add(w_slot(w));
            g_comp.window_count++;
            layer_shell_arrange();
            layer_shell_update_keyboard_focus();
            dirty_expand_window(w);
        } else if (size_changed) {
            layer_shell_arrange();
            dirty_expand_window(w);
        } else {
            dirty_expand_content(w);
        }
    } else if (first_commit) {
        window_place_initial(w);
        dirty_expand_window(w);
    } else {
        dirty_expand_content(w);
    }
    g_comp.needs_present = true;
}

static void wl_surface_iface_set_buffer_transform(struct wl_client* client, struct wl_resource* resource,
                                                   int32_t transform) {
    (void)client; (void)resource; (void)transform;
}

static void wl_surface_iface_set_buffer_scale(struct wl_client* client, struct wl_resource* resource,
                                               int32_t scale) {
    (void)client; (void)resource; (void)scale;
}

static void wl_surface_iface_damage_buffer(struct wl_client* client, struct wl_resource* resource,
                                            int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client; (void)resource; (void)x; (void)y; (void)width; (void)height;
}

static void wl_surface_iface_offset(struct wl_client* client, struct wl_resource* resource,
                                     int32_t x, int32_t y) {
    (void)client; (void)resource; (void)x; (void)y;
}

static const struct wl_surface_interface wl_surface_impl = {
    .destroy = wl_surface_iface_destroy,
    .attach = wl_surface_iface_attach,
    .damage = wl_surface_iface_damage,
    .frame = wl_surface_iface_frame,
    .set_opaque_region = wl_surface_iface_set_opaque_region,
    .set_input_region = wl_surface_iface_set_input_region,
    .commit = wl_surface_iface_commit,
    .set_buffer_transform = wl_surface_iface_set_buffer_transform,
    .set_buffer_scale = wl_surface_iface_set_buffer_scale,
    .damage_buffer = wl_surface_iface_damage_buffer,
    .offset = wl_surface_iface_offset,
};

void wl_surface_resource_destroy(struct wl_resource* resource) {
    ptr_constraints_surface_destroyed(resource);
    crep_window_t* w = wl_resource_get_user_data(resource);
    if (!w) return; /* Surface wurde nie zu einem Fenster (kein xdg_toplevel / layer_surface) */

    w->wl_surface_res = NULL;
    if (w->in_use) wayland_window_teardown(w);
}

/* --- Wayland: wl_region --------------- */

static void wl_region_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void wl_region_iface_add(struct wl_client* client, struct wl_resource* resource,
                                int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    if (width <= 0 || height <= 0) return;
    crep_region_box_t* r = wl_resource_get_user_data(resource);
    const int32_t rx1 = x + width;
    const int32_t ry1 = y + height;

    if (r->empty) {
        r->x0 = x; r->y0 = y; r->x1 = rx1; r->y1 = ry1;
        r->empty = false;
    } else {
        if (x < r->x0) r->x0 = x;
        if (y < r->y0) r->y0 = y;
        if (rx1 > r->x1) r->x1 = rx1;
        if (ry1 > r->y1) r->y1 = ry1;
    }
}

static void wl_region_iface_subtract(struct wl_client* client, struct wl_resource* resource,
                                     int32_t x, int32_t y, int32_t width, int32_t height) {
    (void)client;
    if (width <= 0 || height <= 0) return;
    crep_region_box_t* r = wl_resource_get_user_data(resource);
    if (r->empty) return;
    if (x <= r->x0 && y <= r->y0 && (x + width) >= r->x1 && (y + height) >= r->y1) {
        r->empty = true;
    }
}

static const struct wl_region_interface wl_region_impl = {
    .destroy  = wl_region_iface_destroy,
    .add      = wl_region_iface_add,
    .subtract = wl_region_iface_subtract,
};

static void wl_region_resource_destroy(struct wl_resource* resource) {
    free(wl_resource_get_user_data(resource));
}

static crep_region_box_t region_copy_from_resource(struct wl_resource* region_res) {
    crep_region_box_t box = { .has_region = false, .empty = false };
    if (!region_res) return box;
    const crep_region_box_t* src = wl_resource_get_user_data(region_res);
    if (!src) return box;
    box = *src;
    box.has_region = true;
    return box;
}

/* --- Wayland: zwp_relative_pointer_v1 & zwp_pointer_constraints_v1 ----------- */

typedef struct rel_ptr {
    struct wl_resource* res;
    struct wl_resource* pointer_res; /* NULL, falls wl_pointer vorher zerstört wurde */
    struct wl_list link;
} rel_ptr_t;

typedef enum ptr_constraint_type {
    PTR_CONSTRAINT_LOCKED,
    PTR_CONSTRAINT_CONFINED,
} ptr_constraint_type_t;

typedef struct ptr_constraint {
    ptr_constraint_type_t type;
    uint32_t lifetime;
    bool active;
    bool oneshot_used;

    struct wl_resource* res;
    struct wl_resource* surface_res; /* NULL, if wl_surface has been destroyed */
    struct wl_resource* pointer_res; /* NULL, if wl_pointer has been destroyed */

    /* Active & double-buffered region (surface-local) */
    crep_region_box_t region;
    crep_region_box_t pending_region;
    bool pending_region_dirty;

    bool has_cursor_hint;
    wl_fixed_t hint_x, hint_y;
    bool pending_hint_valid;
    wl_fixed_t pending_hint_x, pending_hint_y;

    struct wl_list link;
} ptr_constraint_t;

static struct wl_list g_rel_ptrs    = { .prev = &g_rel_ptrs,    .next = &g_rel_ptrs };
static struct wl_list g_constraints = { .prev = &g_constraints, .next = &g_constraints };
static ptr_constraint_t* g_active_constraint = NULL;

static bool ptr_window_eligible(const crep_window_t* w);
static struct wl_client* ptr_client_of(const crep_window_t* w);
static void ptr_send_frame(struct wl_resource* r);

static bool ptr_constraint_effective_rect(const ptr_constraint_t* c, const crep_window_t* w,
                                          int32_t* x0, int32_t* y0, int32_t* x1, int32_t* y1) {
    int32_t rx0 = (int32_t)(w->x + w->content_x);
    int32_t ry0 = (int32_t)(w->y + w->content_y);
    int32_t rx1 = rx0 + (int32_t)w->content_w;
    int32_t ry1 = ry0 + (int32_t)w->content_h;

    if (c->region.has_region) {
        if (c->region.empty) return false;
        const int32_t cx0 = rx0 + c->region.x0;
        const int32_t cy0 = ry0 + c->region.y0;
        const int32_t cx1 = rx0 + c->region.x1;
        const int32_t cy1 = ry0 + c->region.y1;
        if (cx0 > rx0) rx0 = cx0;
        if (cy0 > ry0) ry0 = cy0;
        if (cx1 < rx1) rx1 = cx1;
        if (cy1 < ry1) ry1 = cy1;
    }

    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > (int32_t)g_comp.info.width)  rx1 = (int32_t)g_comp.info.width;
    if (ry1 > (int32_t)g_comp.info.height) ry1 = (int32_t)g_comp.info.height;
    if (rx0 >= rx1 || ry0 >= ry1) return false;

    *x0 = rx0; *y0 = ry0; *x1 = rx1; *y1 = ry1;
    return true;
}

static void ptr_constraint_deactivate(ptr_constraint_t* c, bool send_event) {
    if (!c || !c->active) return;

    if (g_active_constraint == c) g_active_constraint = NULL;
    c->active = false;
    if (c->lifetime == ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT) {
        c->oneshot_used = true;
    }

    /* Beim Entsperren optional gesetzten Cursor-Hint anwenden */
    if (c->type == PTR_CONSTRAINT_LOCKED && c->has_cursor_hint && c->surface_res) {
        crep_window_t* w = wl_resource_get_user_data(c->surface_res);
        if (w && w->active) {
            const int32_t tx = (int32_t)(w->x + w->content_x) + wl_fixed_to_int(c->hint_x);
            const int32_t ty = (int32_t)(w->y + w->content_y) + wl_fixed_to_int(c->hint_y);
            compositor_warp_cursor(tx, ty);
        }
        c->has_cursor_hint = false;
    }

    if (send_event && c->res) {
        if (c->type == PTR_CONSTRAINT_LOCKED)
            zwp_locked_pointer_v1_send_unlocked(c->res);
        else
            zwp_confined_pointer_v1_send_unconfined(c->res);
    }
}

static bool ptr_constraint_can_activate(const ptr_constraint_t* c) {
    if (!c || c->oneshot_used || !c->surface_res || !c->pointer_res) return false;
    if (g_comp.drag_window || g_comp.resize_window || g_comp.pressed_btn_window) return false;

    crep_window_t* w = wl_resource_get_user_data(c->surface_res);
    if (!ptr_window_eligible(w)) return false;
    if (g_comp.ptr_focus != w || w->id != g_comp.ptr_focus_id) return false;
    if (g_comp.focused_window != w) return false;

    int32_t x0, y0, x1, y1;
    if (!ptr_constraint_effective_rect(c, w, &x0, &y0, &x1, &y1)) return false;
    return g_comp.mx >= x0 && g_comp.mx < x1 && g_comp.my >= y0 && g_comp.my < y1;
}

void wayland_pointer_constraints_update(void) {
    if (g_active_constraint) {
        ptr_constraint_t* cur = g_active_constraint;
        crep_window_t* w = cur->surface_res ? wl_resource_get_user_data(cur->surface_res) : NULL;
        const bool compositor_grab =
            g_comp.drag_window || g_comp.resize_window || g_comp.pressed_btn_window;

        int32_t x0, y0, x1, y1;
        const bool still_valid =
            !compositor_grab && cur->pointer_res && ptr_window_eligible(w) &&
            g_comp.ptr_focus == w && w->id == g_comp.ptr_focus_id &&
            g_comp.focused_window == w &&
            ptr_constraint_effective_rect(cur, w, &x0, &y0, &x1, &y1);

        if (!still_valid) {
            ptr_constraint_deactivate(cur, true);
        } else if (cur->type == PTR_CONSTRAINT_CONFINED) {
            int32_t cx = g_comp.mx;
            int32_t cy = g_comp.my;
            wayland_pointer_clamp_confined(&cx, &cy);
            if (cx != g_comp.mx || cy != g_comp.my) compositor_warp_cursor(cx, cy);
            return;
        } else {
            return;
        }
    }

    ptr_constraint_t* c;
    wl_list_for_each(c, &g_constraints, link) {
        if (!ptr_constraint_can_activate(c)) continue;
        c->active = true;
        g_active_constraint = c;
        if (c->type == PTR_CONSTRAINT_LOCKED)
            zwp_locked_pointer_v1_send_locked(c->res);
        else
            zwp_confined_pointer_v1_send_confined(c->res);
        return;
    }
}

bool wayland_pointer_is_locked(void) {
    return g_active_constraint && g_active_constraint->type == PTR_CONSTRAINT_LOCKED;
}

bool wayland_pointer_is_constrained(void) {
    return g_active_constraint != NULL;
}

void wayland_pointer_clamp_confined(int32_t* mx, int32_t* my) {
    if (!g_active_constraint || g_active_constraint->type != PTR_CONSTRAINT_CONFINED) return;
    if (!g_active_constraint->surface_res) return;
    crep_window_t* w = wl_resource_get_user_data(g_active_constraint->surface_res);
    if (!w || !w->active) return;

    int32_t x0, y0, x1, y1;
    if (!ptr_constraint_effective_rect(g_active_constraint, w, &x0, &y0, &x1, &y1)) return;
    if (*mx < x0) *mx = x0;
    if (*mx >= x1) *mx = x1 - 1;
    if (*my < y0) *my = y0;
    if (*my >= y1) *my = y1 - 1;
}

static void ptr_constraints_commit_surface(struct wl_resource* surface_res) {
    bool touched = false;
    ptr_constraint_t* c;
    wl_list_for_each(c, &g_constraints, link) {
        if (c->surface_res != surface_res) continue;
        if (c->pending_region_dirty) {
            c->region = c->pending_region;
            c->pending_region_dirty = false;
            touched = true;
        }
        if (c->pending_hint_valid) {
            c->has_cursor_hint = true;
            c->hint_x = c->pending_hint_x;
            c->hint_y = c->pending_hint_y;
            c->pending_hint_valid = false;
        }
    }
    if (touched) wayland_pointer_constraints_update();
}

static void ptr_constraints_surface_destroyed(struct wl_resource* surface_res) {
    ptr_constraint_t* c;
    wl_list_for_each(c, &g_constraints, link) {
        if (c->surface_res != surface_res) continue;
        if (c->active) ptr_constraint_deactivate(c, true);
        c->surface_res = NULL;
    }
}

static void ptr_protocols_pointer_destroyed(struct wl_resource* pointer_res) {
    rel_ptr_t* rp;
    wl_list_for_each(rp, &g_rel_ptrs, link) {
        if (rp->pointer_res == pointer_res) rp->pointer_res = NULL;
    }

    ptr_constraint_t* c;
    wl_list_for_each(c, &g_constraints, link) {
        if (c->pointer_res != pointer_res) continue;
        if (c->active) ptr_constraint_deactivate(c, true);
        c->pointer_res = NULL;
    }
}

static void ptr_send_relative_motion(struct wl_client* c, int32_t dx, int32_t dy) {
    if (dx == 0 && dy == 0) return;

    const uint64_t us = (uint64_t)(now_ns() / 1000);
    const uint32_t utime_hi = (uint32_t)(us >> 32);
    const uint32_t utime_lo = (uint32_t)(us & 0xFFFFFFFFu);
    const wl_fixed_t fdx = wl_fixed_from_int(dx);
    const wl_fixed_t fdy = wl_fixed_from_int(dy);

    rel_ptr_t* rp;
    wl_list_for_each(rp, &g_rel_ptrs, link) {
        if (!rp->pointer_res) continue;
        if (wl_resource_get_client(rp->res) != c) continue;
        zwp_relative_pointer_v1_send_relative_motion(
            rp->res, utime_hi, utime_lo, fdx, fdy, fdx, fdy
        );
    }
}

/* --- zwp_relative_pointer_v1 ------------------------------------------------- */

static void rel_ptr_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct zwp_relative_pointer_v1_interface rel_ptr_impl = {
    .destroy = rel_ptr_iface_destroy,
};

static void rel_ptr_resource_destroy(struct wl_resource* resource) {
    rel_ptr_t* rp = wl_resource_get_user_data(resource);
    wl_list_remove(&rp->link);
    free(rp);
}

static void rel_ptr_mgr_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void rel_ptr_mgr_iface_get_relative_pointer(struct wl_client* client,
                                                   struct wl_resource* resource,
                                                   uint32_t id,
                                                   struct wl_resource* pointer) {
    rel_ptr_t* rp = calloc(1, sizeof(*rp));
    if (!rp) {
        wl_client_post_no_memory(client);
        return;
    }

    struct wl_resource* res = wl_resource_create(
        client, &zwp_relative_pointer_v1_interface, wl_resource_get_version(resource), id
    );
    if (!res) {
        free(rp);
        wl_client_post_no_memory(client);
        return;
    }

    rp->res = res;
    rp->pointer_res = pointer;
    wl_list_insert(g_rel_ptrs.prev, &rp->link);
    wl_resource_set_implementation(res, &rel_ptr_impl, rp, rel_ptr_resource_destroy);
}

static const struct zwp_relative_pointer_manager_v1_interface rel_ptr_mgr_impl = {
    .destroy              = rel_ptr_mgr_iface_destroy,
    .get_relative_pointer = rel_ptr_mgr_iface_get_relative_pointer,
};

static void zwp_relative_pointer_manager_bind(struct wl_client* client, void* data,
                                              uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource* res = wl_resource_create(
        client, &zwp_relative_pointer_manager_v1_interface, (int)version, id
    );
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &rel_ptr_mgr_impl, NULL, NULL);
}

/* --- zwp_locked_pointer_v1 / zwp_confined_pointer_v1 ------------------------- */

static void ptr_constraint_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void locked_ptr_iface_set_cursor_position_hint(struct wl_client* client,
                                                      struct wl_resource* resource,
                                                      wl_fixed_t surface_x,
                                                      wl_fixed_t surface_y) {
    (void)client;
    ptr_constraint_t* c = wl_resource_get_user_data(resource);
    c->pending_hint_valid = true;
    c->pending_hint_x = surface_x;
    c->pending_hint_y = surface_y;
}

static void ptr_constraint_iface_set_region(struct wl_client* client,
                                            struct wl_resource* resource,
                                            struct wl_resource* region) {
    (void)client;
    ptr_constraint_t* c = wl_resource_get_user_data(resource);
    c->pending_region = region_copy_from_resource(region);
    c->pending_region_dirty = true;
}

static const struct zwp_locked_pointer_v1_interface locked_ptr_impl = {
    .destroy                  = ptr_constraint_iface_destroy,
    .set_cursor_position_hint = locked_ptr_iface_set_cursor_position_hint,
    .set_region               = ptr_constraint_iface_set_region,
};

static const struct zwp_confined_pointer_v1_interface confined_ptr_impl = {
    .destroy    = ptr_constraint_iface_destroy,
    .set_region = ptr_constraint_iface_set_region,
};

static void ptr_constraint_resource_destroy(struct wl_resource* resource) {
    ptr_constraint_t* c = wl_resource_get_user_data(resource);
    c->res = NULL;
    if (c->active) ptr_constraint_deactivate(c, false);
    wl_list_remove(&c->link);
    free(c);
}

/* --- zwp_pointer_constraints_v1 ---------------------------------------------- */

static void ptr_constraints_create(struct wl_client* client, struct wl_resource* resource,
                                   uint32_t id, struct wl_resource* surface,
                                   struct wl_resource* pointer, struct wl_resource* region,
                                   uint32_t lifetime, ptr_constraint_type_t type) {
    if (lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT &&
        lifetime != ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT) {
        wl_resource_post_error(resource, 0, "invalid constraint lifetime %u", lifetime);
        return;
    }

    ptr_constraint_t* existing;
    wl_list_for_each(existing, &g_constraints, link) {
        if (existing->surface_res == surface && existing->pointer_res == pointer) {
            wl_resource_post_error(resource, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                                   "pointer constraint already requested for this surface");
            return;
        }
    }

    ptr_constraint_t* c = calloc(1, sizeof(*c));
    if (!c) {
        wl_client_post_no_memory(client);
        return;
    }

    const struct wl_interface* iface = (type == PTR_CONSTRAINT_LOCKED)
        ? &zwp_locked_pointer_v1_interface
        : &zwp_confined_pointer_v1_interface;
    const void* impl = (type == PTR_CONSTRAINT_LOCKED)
        ? (const void*)&locked_ptr_impl
        : (const void*)&confined_ptr_impl;

    struct wl_resource* res = wl_resource_create(client, iface, wl_resource_get_version(resource), id);
    if (!res) {
        free(c);
        wl_client_post_no_memory(client);
        return;
    }

    c->type        = type;
    c->lifetime    = lifetime;
    c->res         = res;
    c->surface_res = surface;
    c->pointer_res = pointer;
    c->region      = region_copy_from_resource(region);

    wl_list_insert(g_constraints.prev, &c->link);
    wl_resource_set_implementation(res, impl, c, ptr_constraint_resource_destroy);

    wayland_pointer_constraints_update();
}

static void ptr_constraints_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void ptr_constraints_iface_lock_pointer(struct wl_client* client, struct wl_resource* resource,
                                               uint32_t id, struct wl_resource* surface,
                                               struct wl_resource* pointer, struct wl_resource* region,
                                               uint32_t lifetime) {
    ptr_constraints_create(client, resource, id, surface, pointer, region,
                           lifetime, PTR_CONSTRAINT_LOCKED);
}

static void ptr_constraints_iface_confine_pointer(struct wl_client* client, struct wl_resource* resource,
                                                  uint32_t id, struct wl_resource* surface,
                                                  struct wl_resource* pointer, struct wl_resource* region,
                                                  uint32_t lifetime) {
    ptr_constraints_create(client, resource, id, surface, pointer, region,
                           lifetime, PTR_CONSTRAINT_CONFINED);
}

static const struct zwp_pointer_constraints_v1_interface ptr_constraints_impl = {
    .destroy         = ptr_constraints_iface_destroy,
    .lock_pointer    = ptr_constraints_iface_lock_pointer,
    .confine_pointer = ptr_constraints_iface_confine_pointer,
};

static void zwp_pointer_constraints_bind(struct wl_client* client, void* data,
                                         uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource* res = wl_resource_create(
        client, &zwp_pointer_constraints_v1_interface, (int)version, id
    );
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &ptr_constraints_impl, NULL, NULL);
}

bool crep_pointer_protocols_init(struct wl_display* display) {
    if (!wl_global_create(display, &zwp_relative_pointer_manager_v1_interface, 1,
                          NULL, zwp_relative_pointer_manager_bind)) {
        printf("wl_global_create(zwp_relative_pointer_manager_v1) failed\n");
        return false;
    }
    if (!wl_global_create(display, &zwp_pointer_constraints_v1_interface, 1,
                          NULL, zwp_pointer_constraints_bind)) {
        printf("wl_global_create(zwp_pointer_constraints_v1) failed\n");
        return false;
    }
    return true;
}

#define MAX_POINTER_RES 64

static struct wl_resource* g_ptr_res[MAX_POINTER_RES];
static int g_ptr_res_count = 0;

static uint32_t input_next_serial(void) {
    return ++g_comp.next_input_serial;
}

static uint32_t input_time_ms(void) {
    return (uint32_t)(now_ns() / 1000000);
}

/* Liefert true, wenn das Fenster ein Wayland-Fenster ist, das Pointer-Events
 * bekommen darf. Vor dem ersten ack_configure ist es laut Protokoll noch
 * nicht gemappt (w->active == false), und minimierte Fenster sind unsichtbar. */
static bool ptr_window_eligible(const crep_window_t* w) {
    return w && w->active && w->is_wayland && !w->minimized && w->wl_surface_res;
}

/* Sendet fn an alle wl_pointer-Resources, die dem Client der Surface gehoeren. */
static struct wl_client* ptr_client_of(const crep_window_t* w) {
    return (w && w->wl_surface_res) ? wl_resource_get_client(w->wl_surface_res) : NULL;
}

static void ptr_send_frame(struct wl_resource* r) {
    /* wl_pointer.frame gibt es erst ab Version 5. */
    if (wl_resource_get_version(r) >= WL_POINTER_FRAME_SINCE_VERSION) wl_pointer_send_frame(r);
}

/* Cursor-Position -> surface-lokale Koordinaten (Content-Bereich) als wl_fixed_t.
 * Kann ausserhalb [0,content_w) liegen (Titelleiste, Rahmen, Implicit Grab):
 * das ist erlaubt, negative Werte sind fuer wl_pointer.motion gueltig. */
static void ptr_local_coords(const crep_window_t* w, wl_fixed_t* fx, wl_fixed_t* fy) {
    *fx = wl_fixed_from_int(g_comp.mx - (int32_t)(w->x + w->content_x));
    *fy = wl_fixed_from_int(g_comp.my - (int32_t)(w->y + w->content_y));
}

/* Pointer verlaesst das aktuelle Fokus-Fenster. Sicher aufrufbar, wenn kein
 * Fokus gesetzt ist. Wird auch beim Teardown genutzt -- deshalb prueft es, ob
 * die Surface noch existiert (sonst waere wl_surface_res schon NULL). */
void ptr_clear_focus(void) {
    crep_window_t* w = g_comp.ptr_focus;
    if (!w) return;

    if (g_active_constraint && g_active_constraint->surface_res == w->wl_surface_res) {
        ptr_constraint_deactivate(g_active_constraint, true);
    }
    compositor_set_cursor_visible(true);

    if (w->active && w->id == g_comp.ptr_focus_id && w->wl_surface_res) {
        struct wl_client* c = ptr_client_of(w);
        const uint32_t serial = input_next_serial();
        for (int i = 0; i < g_ptr_res_count; i++) {
            if (wl_resource_get_client(g_ptr_res[i]) != c) continue;
            wl_pointer_send_leave(g_ptr_res[i], serial, w->wl_surface_res);
            ptr_send_frame(g_ptr_res[i]);
        }
    }

    g_comp.ptr_focus = NULL;
    g_comp.ptr_focus_id = 0;
}

/* Pointer betritt ein Fenster. */
static void ptr_set_focus(crep_window_t* w) {
    if (g_comp.ptr_focus == w && (!w || w->id == g_comp.ptr_focus_id)) return;

    ptr_clear_focus();
    if (!ptr_window_eligible(w)) return;

    g_comp.ptr_focus = w;
    g_comp.ptr_focus_id = w->id;

    struct wl_client* c = ptr_client_of(w);
    wl_fixed_t fx, fy;
    ptr_local_coords(w, &fx, &fy);

    const uint32_t serial = input_next_serial();
    for (int i = 0; i < g_ptr_res_count; i++) {
        if (wl_resource_get_client(g_ptr_res[i]) != c) continue;
        wl_pointer_send_enter(g_ptr_res[i], serial, w->wl_surface_res, fx, fy);
        ptr_send_frame(g_ptr_res[i]);
    }
    wayland_pointer_constraints_update();
}

/* Fenster geht weg (Teardown/Minimize): Fokus und Grab verwerfen, OHNE noch
 * ein leave zu senden, wenn die Surface schon zerstoert wird. */
void ptr_window_gone(const crep_window_t* w) {
    if (g_active_constraint && g_active_constraint->surface_res == w->wl_surface_res) {
        ptr_constraint_deactivate(g_active_constraint, true);
    }
    if (g_comp.ptr_focus != w) return;

    compositor_set_cursor_visible(true);
    g_comp.ptr_focus = NULL;
    g_comp.ptr_focus_id = 0;
    g_comp.ptr_buttons_down = 0;
}

static void ptr_send_motion(int32_t dx, int32_t dy, bool send_abs) {
    crep_window_t* w = g_comp.ptr_focus;
    if (!w || !w->active || w->id != g_comp.ptr_focus_id || !w->wl_surface_res) return;

    struct wl_client* c = ptr_client_of(w);
    wl_fixed_t fx = 0, fy = 0;
    if (send_abs) ptr_local_coords(w, &fx, &fy);

    const uint32_t t = input_time_ms();
    if (send_abs) {
        for (int i = 0; i < g_ptr_res_count; i++) {
            if (wl_resource_get_client(g_ptr_res[i]) != c) continue;
            wl_pointer_send_motion(g_ptr_res[i], t, fx, fy);
        }
    }

    ptr_send_relative_motion(c, dx, dy);

    for (int i = 0; i < g_ptr_res_count; i++) {
        if (wl_resource_get_client(g_ptr_res[i]) != c) continue;
        ptr_send_frame(g_ptr_res[i]);
    }
}

static void ptr_send_button(uint32_t evdev_button, bool pressed) {
    crep_window_t* w = g_comp.ptr_focus;
    if (!w || !w->active || w->id != g_comp.ptr_focus_id || !w->wl_surface_res) return;

    struct wl_client* c = ptr_client_of(w);
    const uint32_t serial = input_next_serial();
    const uint32_t t = input_time_ms();
    const uint32_t st = pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED;

    for (int i = 0; i < g_ptr_res_count; i++) {
        if (wl_resource_get_client(g_ptr_res[i]) != c) continue;
        wl_pointer_send_button(g_ptr_res[i], serial, t, evdev_button, st);
        ptr_send_frame(g_ptr_res[i]);
    }
}

static crep_window_t* ptr_content_window_at(int32_t x, int32_t y) {
    crep_window_t* w = find_window_at(x, y);
    if (!ptr_window_eligible(w)) return NULL;

    const int32_t lx = x - (int32_t)(w->x + w->content_x);
    const int32_t ly = y - (int32_t)(w->y + w->content_y);
    if (lx < 0 || ly < 0 || (uint32_t)lx >= w->content_w || (uint32_t)ly >= w->content_h) return NULL;

    /* Resize-Zone ueberlagert die aeusseren Pixel des Contents (siehe
     * hit_test_resize_edge) -- dort greift der Compositor, nicht der Client. */
    if (hit_test_resize_edge(w, x, y) != RESIZE_NONE) return NULL;
    return w;
}

static void seat_pointer_update(bool moved, int32_t dx, int32_t dy) {
    const bool compositor_grab =
        g_comp.drag_window || g_comp.resize_window || g_comp.pressed_btn_window;

    if (compositor_grab) {
        ptr_clear_focus();
        return;
    }

    if (g_active_constraint) {
        wayland_pointer_constraints_update();
        if (g_active_constraint) {
            if (moved) {
                const bool locked = (g_active_constraint->type == PTR_CONSTRAINT_LOCKED);
                ptr_send_motion(dx, dy, !locked);
            }
            return;
        }
    }

    if (g_comp.ptr_buttons_down && g_comp.ptr_focus) {
        if (moved) ptr_send_motion(dx, dy, true);
        return;
    }

    crep_window_t* target = ptr_content_window_at(g_comp.mx, g_comp.my);
    if (target != g_comp.ptr_focus || (target && target->id != g_comp.ptr_focus_id)) {
        ptr_set_focus(target);
        return;
    }
    if (target) {
        if (moved) ptr_send_motion(dx, dy, true);
        wayland_pointer_constraints_update();
    }
}

void seat_pointer_motion_delta(int32_t dx, int32_t dy) {
    seat_pointer_update(true, dx, dy);
}

void seat_pointer_motion(void) {
    seat_pointer_update(true, 0, 0);
}

void seat_pointer_refocus(void) {
    seat_pointer_update(false, 0, 0);
}

/* Tastenaenderung. changed = XOR-Maske alt/neu, now = neuer Zustand.
 * Rueckgabe: true, wenn der Client das Event bekommen hat (und der
 * Compositor es daher nicht zusaetzlich fuer SSD verwerten soll -- wird
 * derzeit nur informativ genutzt). */
void seat_pointer_buttons(uint8_t changed, uint8_t now) {
    static const struct { uint8_t mask; uint32_t code; } map[] = {
        {MICE_BTN_LEFT, WL_BTN_LEFT},
        {MICE_BTN_RIGHT, WL_BTN_RIGHT},
        {MICE_BTN_MIDDLE, WL_BTN_MIDDLE},
    };

    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (!(changed & map[i].mask)) continue;
        const bool pressed = (now & map[i].mask) != 0;

        if (pressed) {
            /* Neuer Press ohne bestehenden Grab: Fokus jetzt bestimmen, damit
             * enter VOR button kommt (Protokollreihenfolge). */
            if (!g_comp.ptr_buttons_down) {
                crep_window_t* target = ptr_content_window_at(g_comp.mx, g_comp.my);
                if (target != g_comp.ptr_focus || (target && target->id != g_comp.ptr_focus_id))
                    ptr_set_focus(target);
            }
            if (!g_comp.ptr_focus) continue; /* Press ausserhalb eines Client-Contents */

            g_comp.ptr_buttons_down |= map[i].mask;
            ptr_send_button(map[i].code, true);
        } else {
            /* Release nur weiterreichen, wenn wir den Press auch weitergereicht
             * haben -- sonst sieht der Client ein Release ohne Press (z.B. wenn
             * der Press auf der Titelleiste landete). */
            if (!(g_comp.ptr_buttons_down & map[i].mask)) continue;

            g_comp.ptr_buttons_down &= (uint8_t)~map[i].mask;
            ptr_send_button(map[i].code, false);

            /* Letzte Taste losgelassen -> Grab endet, Fokus neu auswerten
             * (der Cursor kann inzwischen ausserhalb des Fensters sein). */
            if (!g_comp.ptr_buttons_down) seat_pointer_motion();
        }
    }
}


/* --- wl_pointer resource ----------------------------------------------------- */
static void wl_pointer_iface_set_cursor(struct wl_client* client, struct wl_resource* resource,
                                        uint32_t serial, struct wl_resource* surface,
                                        int32_t hotspot_x, int32_t hotspot_y) {
    (void)resource; (void)serial; (void)hotspot_x; (void)hotspot_y;
    crep_window_t* w = g_comp.ptr_focus;
    if (!w || ptr_client_of(w) != client) return;
    compositor_set_cursor_visible(surface != NULL);
}

static void wl_pointer_iface_release(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_pointer_interface wl_pointer_impl = {
    .set_cursor = wl_pointer_iface_set_cursor,
    .release = wl_pointer_iface_release,
};

static void wl_pointer_resource_destroy(struct wl_resource* resource) {
    ptr_protocols_pointer_destroyed(resource);
    for (int i = 0; i < g_ptr_res_count; i++) {
        if (g_ptr_res[i] == resource) {
            g_ptr_res[i] = g_ptr_res[--g_ptr_res_count];
            return;
        }
    }
}

/* --- wl_keyboard & XKB v1 Keymap --------------------------------------------- */

#define MAX_KEYBOARD_RES 64
#define MAX_PRESSED_KEYS 32
#define KBD_KEYMAP_SHM   "/crep_xkb_keymap"

static struct wl_resource* g_kbd_res[MAX_KEYBOARD_RES];
static int g_kbd_res_count = 0;

static int g_keymap_fd = -1;
static uint32_t g_keymap_size = 0;

static uint32_t g_pressed_keys[MAX_PRESSED_KEYS];
static int g_pressed_count = 0;

static uint32_t g_mods_depressed = 0;
static uint32_t g_mods_locked = 0;

static const char g_xkb_keymap_str[] =
    "xkb_keymap {\n"
    "xkb_keycodes \"evdev\" {\n"
    "  minimum = 8;\n"
    "  maximum = 255;\n"
    "  <ESC>  = 9;\n"
    "  <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
    "  <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19;\n"
    "  <AE11> = 20; <AE12> = 21; <BKSP> = 22; <TAB>  = 23;\n"
    "  <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28;\n"
    "  <AD06> = 29; <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33;\n"
    "  <AD11> = 34; <AD12> = 35; <RTRN> = 36; <LCTL> = 37;\n"
    "  <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42;\n"
    "  <AC06> = 43; <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47;\n"
    "  <AC11> = 48; <TLDE> = 49; <LFSH> = 50; <BKSL> = 51;\n"
    "  <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56;\n"
    "  <AB06> = 57; <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;\n"
    "  <RTSH> = 62; <KPMU> = 63; <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
    "  <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70; <FK05> = 71;\n"
    "  <FK06> = 72; <FK07> = 73; <FK08> = 74; <FK09> = 75; <FK10> = 76;\n"
    "  <NMLK> = 77; <SCLK> = 78;\n"
    "  <KP7>  = 79; <KP8>  = 80; <KP9>  = 81; <KPSU> = 82;\n"
    "  <KP4>  = 83; <KP5>  = 84; <KP6>  = 85; <KPAD> = 86;\n"
    "  <KP1>  = 87; <KP2>  = 88; <KP3>  = 89; <KP0>  = 90; <KPDL> = 91;\n"
    "  <LSGT> = 94; <FK11> = 95; <FK12> = 96;\n"
    "  <KPEN> = 104; <RCTL> = 105; <KPDV> = 106; <PRSC> = 107; <RALT> = 108;\n"
    "  <HOME> = 110; <UP>   = 111; <PGUP> = 112; <LEFT> = 113; <RGHT> = 114;\n"
    "  <END>  = 115; <DOWN> = 116; <PGDN> = 117; <INS>  = 118; <DELE> = 119;\n"
    "  <PAUS> = 127; <LWIN> = 133; <RWIN> = 134;\n"
    "};\n"
    "xkb_types \"basic\" {\n"
    "  virtual_modifiers NumLock;\n"
    "  type \"ONE_LEVEL\" {\n"
    "    modifiers = none;\n"
    "  };\n"
    "  type \"TWO_LEVEL\" {\n"
    "    modifiers = Shift;\n"
    "    map[Shift] = Level2;\n"
    "  };\n"
    "  type \"ALPHABETIC\" {\n"
    "    modifiers = Shift+Lock;\n"
    "    map[Shift] = Level2;\n"
    "    map[Lock]  = Level2;\n"
    "  };\n"
    "  type \"KEYPAD\" {\n"
    "    modifiers = Shift+NumLock;\n"
    "    map[Shift]   = Level2;\n"
    "    map[NumLock] = Level2;\n"
    "  };\n"
    "};\n"
    "xkb_compatibility \"basic\" {\n"
    "  virtual_modifiers NumLock;\n"
    "  interpret Num_Lock+AnyOf(all) { virtualModifier = NumLock; };\n"
    "};\n"
    "xkb_symbols \"us\" {\n"
    "  key <ESC>  { [ Escape ] };\n"
    "  key <AE01> { [ 1, exclam ] };       key <AE02> { [ 2, at ] };\n"
    "  key <AE03> { [ 3, numbersign ] };   key <AE04> { [ 4, dollar ] };\n"
    "  key <AE05> { [ 5, percent ] };      key <AE06> { [ 6, asciicircum ] };\n"
    "  key <AE07> { [ 7, ampersand ] };    key <AE08> { [ 8, asterisk ] };\n"
    "  key <AE09> { [ 9, parenleft ] };    key <AE10> { [ 0, parenright ] };\n"
    "  key <AE11> { [ minus, underscore ] };\n"
    "  key <AE12> { [ equal, plus ] };\n"
    "  key <BKSP> { [ BackSpace ] };       key <TAB>  { [ Tab, ISO_Left_Tab ] };\n"
    "  key <AD01> { [ q, Q ] }; key <AD02> { [ w, W ] }; key <AD03> { [ e, E ] };\n"
    "  key <AD04> { [ r, R ] }; key <AD05> { [ t, T ] }; key <AD06> { [ y, Y ] };\n"
    "  key <AD07> { [ u, U ] }; key <AD08> { [ i, I ] }; key <AD09> { [ o, O ] };\n"
    "  key <AD10> { [ p, P ] };\n"
    "  key <AD11> { [ bracketleft, braceleft ] };\n"
    "  key <AD12> { [ bracketright, braceright ] };\n"
    "  key <RTRN> { [ Return ] };          key <LCTL> { [ Control_L ] };\n"
    "  key <AC01> { [ a, A ] }; key <AC02> { [ s, S ] }; key <AC03> { [ d, D ] };\n"
    "  key <AC04> { [ f, F ] }; key <AC05> { [ g, G ] }; key <AC06> { [ h, H ] };\n"
    "  key <AC07> { [ j, J ] }; key <AC08> { [ k, K ] }; key <AC09> { [ l, L ] };\n"
    "  key <AC10> { [ semicolon, colon ] };\n"
    "  key <AC11> { [ apostrophe, quotedbl ] };\n"
    "  key <TLDE> { [ grave, asciitilde ] };\n"
    "  key <LFSH> { [ Shift_L ] };\n"
    "  key <BKSL> { [ backslash, bar ] };\n"
    "  key <AB01> { [ z, Z ] }; key <AB02> { [ x, X ] }; key <AB03> { [ c, C ] };\n"
    "  key <AB04> { [ v, V ] }; key <AB05> { [ b, B ] }; key <AB06> { [ n, N ] };\n"
    "  key <AB07> { [ m, M ] };\n"
    "  key <AB08> { [ comma, less ] };\n"
    "  key <AB09> { [ period, greater ] };\n"
    "  key <AB10> { [ slash, question ] };\n"
    "  key <RTSH> { [ Shift_R ] };         key <KPMU> { [ KP_Multiply ] };\n"
    "  key <LALT> { [ Alt_L ] };           key <SPCE> { [ space ] };\n"
    "  key <CAPS> { [ Caps_Lock ] };\n"
    "  key <FK01> { [ F1 ] };  key <FK02> { [ F2 ] };  key <FK03> { [ F3 ] };\n"
    "  key <FK04> { [ F4 ] };  key <FK05> { [ F5 ] };  key <FK06> { [ F6 ] };\n"
    "  key <FK07> { [ F7 ] };  key <FK08> { [ F8 ] };  key <FK09> { [ F9 ] };\n"
    "  key <FK10> { [ F10 ] }; key <FK11> { [ F11 ] }; key <FK12> { [ F12 ] };\n"
    "  key <NMLK> { [ Num_Lock ] };        key <SCLK> { [ Scroll_Lock ] };\n"
    "  key <KP7>  { [ KP_Home, KP_7 ] };   key <KP8>  { [ KP_Up, KP_8 ] };\n"
    "  key <KP9>  { [ KP_Prior, KP_9 ] };  key <KPSU> { [ KP_Subtract ] };\n"
    "  key <KP4>  { [ KP_Left, KP_4 ] };   key <KP5>  { [ KP_Begin, KP_5 ] };\n"
    "  key <KP6>  { [ KP_Right, KP_6 ] };  key <KPAD> { [ KP_Add ] };\n"
    "  key <KP1>  { [ KP_End, KP_1 ] };    key <KP2>  { [ KP_Down, KP_2 ] };\n"
    "  key <KP3>  { [ KP_Next, KP_3 ] };   key <KP0>  { [ KP_Insert, KP_0 ] };\n"
    "  key <KPDL> { [ KP_Delete, KP_Decimal ] };\n"
    "  key <LSGT> { [ less, greater ] };\n"
    "  key <KPEN> { [ KP_Enter ] };        key <RCTL> { [ Control_R ] };\n"
    "  key <KPDV> { [ KP_Divide ] };       key <PRSC> { [ Print ] };\n"
    "  key <RALT> { [ Alt_R ] };\n"
    "  key <HOME> { [ Home ] };            key <UP>   { [ Up ] };\n"
    "  key <PGUP> { [ Prior ] };           key <LEFT> { [ Left ] };\n"
    "  key <RGHT> { [ Right ] };           key <END>  { [ End ] };\n"
    "  key <DOWN> { [ Down ] };            key <PGDN> { [ Next ] };\n"
    "  key <INS>  { [ Insert ] };          key <DELE> { [ Delete ] };\n"
    "  key <PAUS> { [ Pause ] };\n"
    "  key <LWIN> { [ Super_L ] };         key <RWIN> { [ Super_R ] };\n"
    "  modifier_map Shift   { <LFSH>, <RTSH> };\n"
    "  modifier_map Lock    { <CAPS> };\n"
    "  modifier_map Control { <LCTL>, <RCTL> };\n"
    "  modifier_map Mod1    { <LALT>, <RALT> };\n"
    "  modifier_map Mod2    { <NMLK> };\n"
    "  modifier_map Mod4    { <LWIN>, <RWIN> };\n"
    "};\n"
    "};\n";

bool crep_keyboard_init(void) {
    g_keymap_size = (uint32_t)sizeof(g_xkb_keymap_str);
    g_keymap_fd = shm_open(KBD_KEYMAP_SHM, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (g_keymap_fd < 0 || ftruncate(g_keymap_fd, g_keymap_size) < 0) {
        printf("[crep] kbd: keymap shm failed\n");
        if (g_keymap_fd >= 0) close(g_keymap_fd);
        g_keymap_fd = -1;
        return false;
    }

    void* map = mmap(NULL, g_keymap_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_keymap_fd, 0);
    if (map == MAP_FAILED) {
        printf("[crep] kbd: keymap mmap failed\n");
        close(g_keymap_fd);
        g_keymap_fd = -1;
        shm_unlink(KBD_KEYMAP_SHM);
        return false;
    }

    memcpy(map, g_xkb_keymap_str, g_keymap_size);
    munmap(map, g_keymap_size);
    shm_unlink(KBD_KEYMAP_SHM);
    return true;
}

static uint32_t kbd_mods_to_xkb_depressed(uint32_t m) {
    uint32_t xkb = 0;
    if (m & KBD_MOD_SHIFT) xkb |= (1u << 0); /* Shift */
    if (m & KBD_MOD_CTRL)  xkb |= (1u << 2); /* Control */
    if (m & KBD_MOD_ALT)   xkb |= (1u << 3); /* Mod1 */
    if (m & KBD_MOD_SUPER) xkb |= (1u << 6); /* Mod4 */
    return xkb;
}

static void kbd_fill_pressed_array(struct wl_array* keys) {
    wl_array_init(keys);
    for (int i = 0; i < g_pressed_count; i++) {
        uint32_t* k = wl_array_add(keys, sizeof(uint32_t));
        if (k) *k = g_pressed_keys[i];
    }
}

static void kbd_track_pressed(uint32_t key, bool pressed) {
    if (pressed) {
        for (int i = 0; i < g_pressed_count; i++) {
            if (g_pressed_keys[i] == key) return;
        }
        if (g_pressed_count < MAX_PRESSED_KEYS) {
            g_pressed_keys[g_pressed_count++] = key;
        }
    } else {
        for (int i = 0; i < g_pressed_count; i++) {
            if (g_pressed_keys[i] == key) {
                g_pressed_keys[i] = g_pressed_keys[--g_pressed_count];
                return;
            }
        }
    }
}

void kbd_clear_focus(void) {
    crep_window_t* w = g_comp.kbd_focus;
    if (!w) return;

    if (w->active && w->id == g_comp.kbd_focus_id && w->wl_surface_res) {
        struct wl_client* c = ptr_client_of(w);
        const uint32_t serial = input_next_serial();
        for (int i = 0; i < g_kbd_res_count; i++) {
            if (wl_resource_get_client(g_kbd_res[i]) != c) continue;
            wl_keyboard_send_leave(g_kbd_res[i], serial, w->wl_surface_res);
        }
    }

    g_comp.kbd_focus = NULL;
    g_comp.kbd_focus_id = 0;
}

void kbd_set_focus(crep_window_t* w) {
    if (g_comp.kbd_focus == w && (!w || w->id == g_comp.kbd_focus_id)) return;

    kbd_clear_focus();
    if (!ptr_window_eligible(w)) return;

    g_comp.kbd_focus = w;
    g_comp.kbd_focus_id = w->id;

    struct wl_client* c = ptr_client_of(w);
    struct wl_array keys;
    kbd_fill_pressed_array(&keys);

    const uint32_t serial = input_next_serial();
    for (int i = 0; i < g_kbd_res_count; i++) {
        if (wl_resource_get_client(g_kbd_res[i]) != c) continue;
        wl_keyboard_send_enter(g_kbd_res[i], serial, w->wl_surface_res, &keys);
        wl_keyboard_send_modifiers(g_kbd_res[i], serial, g_mods_depressed, 0, g_mods_locked, 0);
    }

    wl_array_release(&keys);
}

void kbd_window_gone(const crep_window_t* w) {
    if (g_comp.kbd_focus != w) return;
    g_comp.kbd_focus = NULL;
    g_comp.kbd_focus_id = 0;
}

static bool g_super_alone = false;

void seat_keyboard_key(uint32_t evdev_key, uint8_t action, uint32_t kbd_mods, uint64_t timestamp_ns) {
    /* Wayland wl_keyboard.key kennt nur RELEASED (0) und PRESSED (1);
     * Key-Repeat machen Clients selbst anhand von repeat_info. */
    if (action == KBD_ACTION_REPEAT) return;

    const bool pressed = (action == KBD_ACTION_PRESS);
    kbd_track_pressed(evdev_key, pressed);

    /* Global compositor hotkeys:
     * - Alt+Tab: cycle normal toplevel focus
     * - Solo Super tap (press + release without another key): emit SuperPressed */
    if (evdev_key == 125 || evdev_key == 126) {
        if (pressed) {
            g_super_alone = true;
        } else if (g_super_alone) {
            g_super_alone = false;
            compositor_emit_super_pressed();
        }
    } else if (pressed) {
        g_super_alone = false;
    }

    if (pressed && evdev_key == 15 /* KEY_TAB */ && (kbd_mods & KBD_MOD_ALT)) {
        window_cycle_focus();
        return;
    }

    const uint32_t new_depressed = kbd_mods_to_xkb_depressed(kbd_mods);
    uint32_t new_locked = g_mods_locked;
    if (pressed) {
        if (evdev_key == 58) new_locked ^= (1u << 1); /* KEY_CAPSLOCK -> Lock */
        if (evdev_key == 69) new_locked ^= (1u << 4); /* KEY_NUMLOCK  -> Mod2 */
    }
    const bool mods_changed = (new_depressed != g_mods_depressed || new_locked != g_mods_locked);
    g_mods_depressed = new_depressed;
    g_mods_locked = new_locked;

    crep_window_t* w = g_comp.kbd_focus;
    if (!w || !w->active || w->id != g_comp.kbd_focus_id || !w->wl_surface_res) return;

    struct wl_client* c = ptr_client_of(w);
    const uint32_t serial = input_next_serial();
    const uint32_t t = timestamp_ns ? (uint32_t)(timestamp_ns / 1000000ULL) : input_time_ms();
    const uint32_t st = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;

    for (int i = 0; i < g_kbd_res_count; i++) {
        if (wl_resource_get_client(g_kbd_res[i]) != c) continue;
        wl_keyboard_send_key(g_kbd_res[i], serial, t, evdev_key, st);
        if (mods_changed) {
            wl_keyboard_send_modifiers(g_kbd_res[i], serial, g_mods_depressed, 0, g_mods_locked, 0);
        }
    }
}

static void wl_keyboard_iface_release(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_keyboard_interface wl_keyboard_impl = {
    .release = wl_keyboard_iface_release,
};

static void wl_keyboard_resource_destroy(struct wl_resource* resource) {
    for (int i = 0; i < g_kbd_res_count; i++) {
        if (g_kbd_res[i] == resource) {
            g_kbd_res[i] = g_kbd_res[--g_kbd_res_count];
            return;
        }
    }
}

/* --- wl_seat resource -------------------------------------------------------- */
static void seat_iface_get_pointer(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    if (g_ptr_res_count >= MAX_POINTER_RES) {
        wl_resource_post_no_memory(resource);
        return;
    }

    struct wl_resource* ptr = wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(resource), id);
    if (!ptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(ptr, &wl_pointer_impl, NULL, wl_pointer_resource_destroy);
    g_ptr_res[g_ptr_res_count++] = ptr;

    /* Hat der Client sein Pointer-Objekt erst NACH dem Betreten angelegt
     * (Fokusfenster gehoert ihm schon), muss er das enter nachgeliefert bekommen,
     * sonst bleibt er "blind", bis die Maus das Fenster verlaesst und wieder
     * betritt. */
    crep_window_t* w = g_comp.ptr_focus;
    if (w && w->active && w->id == g_comp.ptr_focus_id && w->wl_surface_res &&
        wl_resource_get_client(w->wl_surface_res) == client) {
        wl_fixed_t fx, fy;
        ptr_local_coords(w, &fx, &fy);
        wl_pointer_send_enter(ptr, input_next_serial(), w->wl_surface_res, fx, fy);
        ptr_send_frame(ptr);
    }
}

static void seat_iface_get_keyboard(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    if (g_comp.kbd < 0 || g_keymap_fd < 0) {
        wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY, "wl_seat hat keine Keyboard-Capability");
        return;
    }
    if (g_kbd_res_count >= MAX_KEYBOARD_RES) {
        wl_resource_post_no_memory(resource);
        return;
    }

    const int ver = wl_resource_get_version(resource);
    struct wl_resource* kbd = wl_resource_create(client, &wl_keyboard_interface, ver, id);
    if (!kbd) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(kbd, &wl_keyboard_impl, NULL, wl_keyboard_resource_destroy);
    g_kbd_res[g_kbd_res_count++] = kbd;

    wl_keyboard_send_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, g_keymap_fd, g_keymap_size);
    if (ver >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
        wl_keyboard_send_repeat_info(kbd, 25, 400);
    }

    /* Late-Bind: Fenster hat bereits Fokus -> enter + modifiers nachliefern */
    crep_window_t* w = g_comp.kbd_focus;
    if (w && w->active && w->id == g_comp.kbd_focus_id && w->wl_surface_res &&
        wl_resource_get_client(w->wl_surface_res) == client) {
        struct wl_array keys;
        kbd_fill_pressed_array(&keys);
        const uint32_t serial = input_next_serial();
        wl_keyboard_send_enter(kbd, serial, w->wl_surface_res, &keys);
        wl_keyboard_send_modifiers(kbd, serial, g_mods_depressed, 0, g_mods_locked, 0);
        wl_array_release(&keys);
        }
}

static void seat_iface_get_touch(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    (void)client; (void)id;
    wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY, "wl_seat hat keine Touch-Capability");
}

static void seat_iface_release(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_seat_interface wl_seat_impl = {
    .get_pointer = seat_iface_get_pointer,
    .get_keyboard = seat_iface_get_keyboard,
    .get_touch = seat_iface_get_touch,
    .release = seat_iface_release,
};

void wl_seat_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource* resource = wl_resource_create(client, &wl_seat_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &wl_seat_impl, NULL, NULL);

    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (g_comp.kbd >= 0 && g_keymap_fd >= 0) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    wl_seat_send_capabilities(resource, caps);
    if (version >= WL_SEAT_NAME_SINCE_VERSION) wl_seat_send_name(resource, "seat0");
}

/* --- Wayland: wl_compositor -------------------------------------------------- */

static void compositor_iface_create_surface(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    /* Surface wird "geparkt" angelegt: user_data ist NULL, bis
     * xdg_wm_base.get_xdg_surface() sie in ein echtes Fenster verwandelt
     * (siehe xdg_wm_base_iface_get_xdg_surface). Requests auf einer noch
     * geparkten Surface (attach/commit) sind dank der NULL-Checks in den
     * jeweiligen Handlern No-Ops. */
    struct wl_resource* surface_res = wl_resource_create(
        client, &wl_surface_interface, wl_resource_get_version(resource), id
    );
    if (!surface_res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface_res, &wl_surface_impl, NULL, wl_surface_resource_destroy);
}

static void compositor_iface_create_region(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    (void)resource;
    crep_region_box_t* r = calloc(1, sizeof(*r));
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    r->has_region = true;
    r->empty = true;

    struct wl_resource* reg = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!reg) {
        free(r);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(reg, &wl_region_impl, r, wl_region_resource_destroy);
}

static const struct wl_compositor_interface wl_compositor_impl = {
    .create_surface = compositor_iface_create_surface,
    .create_region = compositor_iface_create_region,
};

void wl_compositor_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource* resource = wl_resource_create(client, &wl_compositor_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &wl_compositor_impl, NULL, NULL);
}

/* --- Wayland: wl_output ------------------------------------------------------ */

static void output_iface_release(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_output_interface wl_output_impl = {
    .release = output_iface_release,
};

void wl_output_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource* resource = wl_resource_create(client, &wl_output_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &wl_output_impl, NULL, NULL);

    wl_output_send_geometry(
        resource, 0, 0, 1920, 1080, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Vespera", "Framebuffer", WL_OUTPUT_TRANSFORM_NORMAL
    );

    wl_output_send_mode(
        resource,
        WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
        (int32_t)g_comp.info.width,
        (int32_t)g_comp.info.height,
        60000 /* mHz (60 Hz) */
    );

    if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) wl_output_send_scale(resource, 1);
    if (version >= WL_OUTPUT_NAME_SINCE_VERSION) wl_output_send_name(resource, "fb0");
    if (version >= WL_OUTPUT_DESCRIPTION_SINCE_VERSION) wl_output_send_description(resource, "VesperaOS Framebuffer");
    if (version >= WL_OUTPUT_DONE_SINCE_VERSION) wl_output_send_done(resource);
}

/* --- Wayland: drmbuf */

#define CREP_RENDER_NODE "/dev/dri/renderD128"
#define DMABUF_TABLE_SHM "/crep_dmabuf_fmt"

typedef struct dmabuf_fmt_entry {
    uint32_t format;
    uint32_t pad;
    uint64_t modifier;
} dmabuf_fmt_entry_t;
_Static_assert(sizeof(dmabuf_fmt_entry_t) == 16, "format_table-Eintrag muss 16 Byte gross sein");

static const uint32_t g_dmabuf_formats[] = {
    DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888,
    DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888,
};
#define DMABUF_NUM_FORMATS (sizeof(g_dmabuf_formats) / sizeof(g_dmabuf_formats[0]))

static dev_t g_dmabuf_dev;
static int g_dmabuf_table_fd = -1;
static uint32_t g_dmabuf_table_size;

static void dmabuf_buffer_init(dmabuf_buffer_t* b) {
    memset(b, 0, sizeof(*b));
    for (int i = 0; i < DMABUF_MAX_PLANES; i++) b->fd[i] = -1;
    b->modifier = DRM_FORMAT_MOD_INVALID;
}

static void dmabuf_buffer_close_fds(dmabuf_buffer_t* b) {
    for (int i = 0; i < DMABUF_MAX_PLANES; i++) {
        if (b->fd[i] >= 0) close(b->fd[i]);
        b->fd[i] = -1;
    }
}

static void dmabuf_buffer_unmap(dmabuf_buffer_t* b) {
    if (b->map) munmap(b->map, b->map_len);
    b->map = NULL;
    b->map_len = 0;
}

static bool dmabuf_buffer_map(dmabuf_buffer_t* b) {
    const size_t len = (size_t)b->offset[0] + (size_t)b->stride[0] * (size_t)b->height;
    void* m = mmap(NULL, len, PROT_READ, MAP_SHARED, b->fd[0], 0);
    if (m == MAP_FAILED) return false;
    b->map = m;
    b->map_len = len;
    return true;
}

static bool dmabuf_format_supported(uint32_t format) {
    for (size_t i = 0; i < DMABUF_NUM_FORMATS; i++)
        if (g_dmabuf_formats[i] == format) return true;
    return false;
}

static bool dmabuf_modifier_supported(uint64_t modifier) {
    return modifier == DRM_FORMAT_MOD_LINEAR || modifier == DRM_FORMAT_MOD_INVALID;
}

/* --- wl_buffer (dmabuf-backed) ---------------------------------------------- */
static void dmabuf_wl_buffer_destroy_req(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct wl_buffer_interface dmabuf_wl_buffer_impl = {
    .destroy = dmabuf_wl_buffer_destroy_req,
};

static void dmabuf_wl_buffer_resource_destroy(struct wl_resource* resource) {
    dmabuf_buffer_t* b = wl_resource_get_user_data(resource);
    dmabuf_buffer_unmap(b);
    dmabuf_buffer_close_fds(b);
    free(b);
}

const dmabuf_buffer_t* dmabuf_buffer_from_resource(struct wl_resource* buffer_res) {
    if (!buffer_res || !wl_resource_instance_of(buffer_res, &wl_buffer_interface, &dmabuf_wl_buffer_impl))
        return NULL;
    return wl_resource_get_user_data(buffer_res);
}

static struct wl_resource* dmabuf_buffer_create_resource(struct wl_client* client, uint32_t id,
                                                          dmabuf_buffer_t* attr) {
    dmabuf_buffer_t* b = malloc(sizeof(*b));
    if (!b) return NULL;
    *b = *attr;

    struct wl_resource* res = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!res) {
        free(b);
        return NULL;
    }
    wl_resource_set_implementation(res, &dmabuf_wl_buffer_impl, b, dmabuf_wl_buffer_resource_destroy);
    dmabuf_buffer_init(attr);
    return res;
}

/* --- zwp_linux_buffer_params_v1 ---------------------------------------------- */
typedef struct dmabuf_params {
    dmabuf_buffer_t attr;
    bool used;
} dmabuf_params_t;

static void params_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void params_iface_add(struct wl_client* client, struct wl_resource* resource, int32_t fd,
                             uint32_t plane_idx, uint32_t offset, uint32_t stride,
                             uint32_t modifier_hi, uint32_t modifier_lo) {
    (void)client;
    dmabuf_params_t* p = wl_resource_get_user_data(resource);

    if (p->used) {
        close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "params already used");
        return;
    }
    if (plane_idx >= DMABUF_MAX_PLANES) {
        close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                               "plane_idx %u is out of range", plane_idx);
        return;
    }
    if (p->attr.plane_mask & (1u << plane_idx)) {
        close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                               "plane %u already set", plane_idx);
        return;
    }

    const uint64_t modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;
    /* Alle Planes eines Buffers muessen denselben Modifier tragen. */
    if (p->attr.plane_mask && p->attr.modifier != modifier) {
        close(fd);
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                               "Modifiers for different planes do not match");
        return;
    }

    p->attr.fd[plane_idx] = fd;
    p->attr.offset[plane_idx] = offset;
    p->attr.stride[plane_idx] = stride;
    p->attr.modifier = modifier;
    p->attr.plane_mask |= 1u << plane_idx;
}

static struct wl_resource* params_make_buffer(struct wl_client* client, struct wl_resource* resource,
                                               uint32_t buffer_id, int32_t width, int32_t height,
                                               uint32_t format, uint32_t flags, bool immed, bool* fatal) {
    dmabuf_params_t* p = wl_resource_get_user_data(resource);
    *fatal = true;

    if (p->used) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED,
                               "params has already been used");
        return NULL;
    }
    p->used = true;

    if (!(p->attr.plane_mask & 1u)) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "plane 0 missing");
        return NULL;
    }

    if (p->attr.plane_mask & (p->attr.plane_mask + 1)) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                               "Plane not fully filled");
        return NULL;
    }
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                               "Invalid size %dx%d", width, height);
        return NULL;
    }
    if (!dmabuf_format_supported(format) || !dmabuf_modifier_supported(p->attr.modifier)) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                               "Format 0x%08x / Modifier 0x%llx not supported", format,
                               (unsigned long long)p->attr.modifier);
        return NULL;
    }

    if (p->attr.plane_mask != 1u) {
        wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                               "Format 0x%08x has only one plane", format);
        return NULL;
    }

    if (flags != 0) {
        if (immed)
            wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                   "flags 0x%x not supported", flags);
        else
            *fatal = false;
        return NULL;
    }

    p->attr.width = width;
    p->attr.height = height;
    p->attr.format = format;
    p->attr.flags = flags;

    if (!dmabuf_buffer_map(&p->attr)) {
        printf("[crep] dmabuf: mmap fehlgeschlagen fd=%d errno=%d\n", p->attr.fd[0], errno);
        if (immed)
            wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                                   "dmabuf not mappable");
        else
            *fatal = false;
        return NULL;
    }

    struct wl_resource* buf = dmabuf_buffer_create_resource(client, buffer_id, &p->attr);
    if (!buf) {
        dmabuf_buffer_unmap(&p->attr);
        wl_client_post_no_memory(client);
        return NULL;
    }

    printf("[dmabuf-new] wl_buf_id=%u fd=%d size=%dx%d t=%llu\n",
       wl_resource_get_id(buf), p->attr.fd[0], width, height,
       (unsigned long long)(now_ns() / 1000));

    return buf;
}

static void params_iface_create(struct wl_client* client, struct wl_resource* resource,
                                int32_t width, int32_t height, uint32_t format, uint32_t flags) {
    bool fatal;
    struct wl_resource* buf = params_make_buffer(client, resource, 0, width, height, format, flags, false, &fatal);
    if (buf)
        zwp_linux_buffer_params_v1_send_created(resource, buf);
    else if (!fatal)
        zwp_linux_buffer_params_v1_send_failed(resource);
}

static void params_iface_create_immed(struct wl_client* client, struct wl_resource* resource,
                                      uint32_t buffer_id, int32_t width, int32_t height,
                                      uint32_t format, uint32_t flags) {
    bool fatal;
    (void)params_make_buffer(client, resource, buffer_id, width, height, format, flags, true, &fatal);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = params_iface_destroy,
    .add = params_iface_add,
    .create = params_iface_create,
    .create_immed = params_iface_create_immed,
};

static void params_resource_destroy(struct wl_resource* resource) {
    dmabuf_params_t* p = wl_resource_get_user_data(resource);
    dmabuf_buffer_close_fds(&p->attr);
    free(p);
}

/* --- zwp_linux_dmabuf_feedback_v1 --------------------------------------------- */
static void feedback_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
    .destroy = feedback_iface_destroy,
};

static void dmabuf_send_feedback(struct wl_resource* fb) {
    struct wl_array dev, idx;
    wl_array_init(&dev);
    wl_array_init(&idx);

    dev_t* d = wl_array_add(&dev, sizeof(dev_t));
    uint16_t* ix = wl_array_add(&idx, DMABUF_NUM_FORMATS * sizeof(uint16_t) * 1);
    if (!d || !ix) {
        wl_array_release(&dev);
        wl_array_release(&idx);
        wl_resource_post_no_memory(fb);
        return;
    }
    *d = g_dmabuf_dev;

    for (size_t i = 0; i < DMABUF_NUM_FORMATS; i++) ix[i] = (uint16_t)i;

    zwp_linux_dmabuf_feedback_v1_send_format_table(fb, g_dmabuf_table_fd, g_dmabuf_table_size);
    zwp_linux_dmabuf_feedback_v1_send_main_device(fb, &dev);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb, &dev);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb, &idx);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb);
    zwp_linux_dmabuf_feedback_v1_send_done(fb);

    wl_array_release(&dev);
    wl_array_release(&idx);
}

static void dmabuf_create_feedback(struct wl_client* client, struct wl_resource* dmabuf_res, uint32_t id) {
    struct wl_resource* fb = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                                                wl_resource_get_version(dmabuf_res), id);
    if (!fb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fb, &feedback_impl, NULL, NULL);
    dmabuf_send_feedback(fb);
}


/* --- zwp_linux_dmabuf_v1 ------------------------------------------------------ */
static void dmabuf_iface_destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void dmabuf_iface_create_params(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    dmabuf_params_t* p = malloc(sizeof(*p));
    if (!p) {
        wl_client_post_no_memory(client);
        return;
    }
    dmabuf_buffer_init(&p->attr);
    p->used = false;

    struct wl_resource* res = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                                 wl_resource_get_version(resource), id);
    if (!res) {
        free(p);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &params_impl, p, params_resource_destroy);
}

static void dmabuf_iface_get_default_feedback(struct wl_client* client, struct wl_resource* resource, uint32_t id) {
    dmabuf_create_feedback(client, resource, id);
}

static void dmabuf_iface_get_surface_feedback(struct wl_client* client, struct wl_resource* resource,
                                              uint32_t id, struct wl_resource* surface) {
    (void)surface;
    dmabuf_create_feedback(client, resource, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = dmabuf_iface_destroy,
    .create_params = dmabuf_iface_create_params,
    .get_default_feedback = dmabuf_iface_get_default_feedback,
    .get_surface_feedback = dmabuf_iface_get_surface_feedback,
};

void zwp_linux_dmabuf_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource* resource = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, (int)version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &dmabuf_impl, NULL, NULL);

    if (version >= 4) return;

    for (size_t i = 0; i < DMABUF_NUM_FORMATS; i++) {
        if (version >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION) {
            const uint64_t m = DRM_FORMAT_MOD_LINEAR;
            zwp_linux_dmabuf_v1_send_modifier(resource, g_dmabuf_formats[i], (uint32_t)(m >> 32), (uint32_t)m);
        } else {
            zwp_linux_dmabuf_v1_send_format(resource, g_dmabuf_formats[i]);
        }
    }
}

bool crep_dmabuf_init(struct wl_display* display) {
    struct stat st;
    if (stat(CREP_RENDER_NODE, &st) != 0) {
        printf("[crep] dmabuf: stat(%s) failed\n", CREP_RENDER_NODE);
        return false;
    }
    g_dmabuf_dev = st.st_rdev;

    g_dmabuf_table_size = (uint32_t)(DMABUF_NUM_FORMATS * sizeof(dmabuf_fmt_entry_t));
    g_dmabuf_table_fd = shm_open(DMABUF_TABLE_SHM, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (g_dmabuf_table_fd == -1 || ftruncate(g_dmabuf_table_fd, g_dmabuf_table_size) == -1) {
        printf("[crep] dmabuf: format_table shm failed\n");
        return false;
    }
    dmabuf_fmt_entry_t* tbl = mmap(NULL, g_dmabuf_table_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_dmabuf_table_fd, 0);
    if (tbl == MAP_FAILED) {
        printf("[crep] dmabuf: format_table mmap failed\n");
        return false;
    }
    for (size_t i = 0; i < DMABUF_NUM_FORMATS; i++) {
        tbl[i].format = g_dmabuf_formats[i];
        tbl[i].pad = 0;
        tbl[i].modifier = DRM_FORMAT_MOD_LINEAR;
    }
    munmap(tbl, g_dmabuf_table_size);
    shm_unlink(DMABUF_TABLE_SHM);

    if (!wl_global_create(display, &zwp_linux_dmabuf_v1_interface, 4, NULL, zwp_linux_dmabuf_bind)) {
        printf("wl_global_create(zwp_linux_dmabuf_v1) failed\n");
        return false;
    }

    return true;
}