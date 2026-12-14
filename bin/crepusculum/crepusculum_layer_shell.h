// crepusculum_layer_shell.h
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
#ifndef VESPERAOS_CREPUSCULUM_LAYER_SHELL_H
#define VESPERAOS_CREPUSCULUM_LAYER_SHELL_H

#include <stdbool.h>
#include <stdint.h>

struct wl_display;
struct crep_window;

/* Registers the zwlr_layer_shell_v1 global on the Wayland display. */
bool crep_layer_shell_init(struct wl_display* display);

/* Applies double-buffered layer state on wl_surface.commit, arranges layers/struts,
 * and sends zwlr_layer_surface_v1.configure when needed.
 * Returns false if a protocol error was posted (caller should abort commit). */
bool layer_shell_handle_commit(struct crep_window* w, bool has_new_buffer, bool null_buffer_attached);

/* Recomputes struts and geometry for all mapped/configured layer surfaces. */
void layer_shell_arrange(void);

/* Returns the topmost active TOP/OVERLAY layer surface requesting EXCLUSIVE
 * keyboard interactivity, or NULL if none. */
struct crep_window* layer_shell_find_exclusive_kbd_surface(void);

/* Synchronizes seat keyboard focus with exclusive layer surfaces (or restores
 * g_comp.focused_window when no exclusive layer surface is mapped). */
void layer_shell_update_keyboard_focus(void);

#endif // VESPERAOS_CREPUSCULUM_LAYER_SHELL_H
