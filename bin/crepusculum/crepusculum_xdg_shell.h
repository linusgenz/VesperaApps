// crepusculum_xdg_shell.h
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
#ifndef VESPERAOS_CREPUSCULUM_XDG_SHELL_H
#define VESPERAOS_CREPUSCULUM_XDG_SHELL_H

#include "stdint.h"
struct wl_client;

void xdg_wm_base_bind(struct wl_client* client, void* data, uint32_t version, uint32_t id);

void xdg_wm_base_ping_tick(void);

#endif //VESPERAOS_CREPUSCULUM_XDG_SHELL_H
