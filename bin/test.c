// test.c
// VesperaOS - operating system for the x86_64 architecture
//
// Copyright (c) 2026 Linus Genz <linuslinuxgenz@gmail.com>
//
// Created by Linus Genz on 17.09.26.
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

#include <stdlib.h>
#include <stdio.h>

int main(void) {
    void *blocks[100];
    for (int i = 0; i < 100; i++) {
        blocks[i] = malloc(64 + (i % 7) * 32);
    }
    for (int i = 0; i < 100; i += 2) {
        free(blocks[i]);
    }
    for (int i = 0; i < 100; i++) {
        void *p = malloc(128);
        free(p);
    }
    for (int i = 1; i < 100; i += 2) {
        free(blocks[i]);
    }
    printf("OK, no crash\n");
    return 0;
}