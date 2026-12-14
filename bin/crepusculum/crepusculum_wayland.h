// crepusculum_wayland.h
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
#ifndef VESPERAOS_CREPUSCULUM_WAYLAND_H
#define VESPERAOS_CREPUSCULUM_WAYLAND_H

#include <stdint.h>

#define SEAT_VERSION 5
#define OUTPUT_VERSION 4

bool crep_pointer_protocols_init(struct wl_display* display);

void seat_pointer_motion_delta(int32_t dx, int32_t dy);
void wayland_pointer_constraints_update(void);
bool wayland_pointer_is_locked(void);
bool wayland_pointer_is_constrained(void);
void wayland_pointer_clamp_confined(int32_t* mx, int32_t* my);

void seat_pointer_buttons(uint8_t changed, uint8_t now);

void ptr_clear_focus(void);

void seat_pointer_refocus(void);

void ptr_window_gone(const crep_window_t* w);

void wl_seat_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id);

void wl_compositor_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id);

void wl_output_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id);

void wayland_send_frame_callbacks(void);

void wayland_frame_callbacks_detach(crep_window_t* w);

void wayland_window_release_held_buffer(crep_window_t* w, bool send_release);

bool crep_dmabuf_init(struct wl_display* display);

bool crep_keyboard_init(void);
void seat_keyboard_key(uint32_t evdev_key, uint8_t action, uint32_t kbd_mods, uint64_t timestamp_ns);
void kbd_set_focus(crep_window_t* w);
void kbd_clear_focus(void);
void kbd_window_gone(const crep_window_t* w);

#endif //VESPERAOS_CREPUSCULUM_WAYLAND_H
