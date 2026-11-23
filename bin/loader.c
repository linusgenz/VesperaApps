// loader.c
// VesperaOS - operating system for the x86_64 architecture
//
// Copyright (c) 2026 Linus Genz <linuslinuxgenz@gmail.com>
//
// Created by Linus Genz on 19.09.26.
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

#include <stdio.h>
#include <stdint.h>

#include <realm.h>

int main(void)
{
    const char *path = "/bin/vespera_gl_offscreen_test";

    char *argv[] = {
        "vespera_gl_offscreen_test",
        NULL
    };

    RealmID realms[2];

    /* Erste Instanz starten */
    realms[0] = spawn_realm(
        path,
        argv,
        NULL,
        NULL
    );

    if ((int64_t)realms[0] < 0) {
        printf("failed to spawn first realm: %ld\n",
               (long)realms[0]);
        return 1;
    }
    printf("spawned first realm\n");

    /* Zweite Instanz starten */
    realms[1] = spawn_realm(
        path,
        argv,
        NULL,
        NULL
    );

    if ((int64_t)realms[1] < 0) {
        printf("failed to spawn second realm: %ld\n",
               (long)realms[1]);

        exit_realm(realms[0], 1);
        return 1;
    }
    printf("spawned second realm\n");

    /*
     * Beide Realms laufen jetzt parallel.
     * Erst hier warten wir auf deren Ende.
     */
    int status;

    if (wait_realm(realms[0], &status, 0) < 0) {
        printf("failed to wait for first realm\n");
        return 1;
    }

    if (wait_realm(realms[1], &status, 0) < 0) {
        printf("failed to wait for second realm\n");
        return 1;
    }

    return 0;
}