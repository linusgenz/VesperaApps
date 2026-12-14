// crepusculum_foreign_toplevel.h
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
#ifndef VESPERAOS_CREPUSCULUM_FOREIGN_TOPLEVEL_H
#define VESPERAOS_CREPUSCULUM_FOREIGN_TOPLEVEL_H

#include <stdbool.h>

struct wl_display;
struct crep_window;

/* Registers the zwlr_foreign_toplevel_manager_v1 global on the Wayland display. */
bool crep_foreign_toplevel_init(struct wl_display* display);

/* Lifecycle hooks called by crepusculum / xdg_shell for normal toplevel windows. */
void foreign_toplevel_notify_created(struct crep_window* w);
void foreign_toplevel_notify_title(struct crep_window* w);
void foreign_toplevel_notify_app_id(struct crep_window* w);
void foreign_toplevel_notify_state(struct crep_window* w);
void foreign_toplevel_notify_closed(struct crep_window* w);

#endif // VESPERAOS_CREPUSCULUM_FOREIGN_TOPLEVEL_H
