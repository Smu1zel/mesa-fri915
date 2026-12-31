/* SPDX-License-Identifier: MIT */
#pragma once

/* Holds back the pictures of a program that does not wait for the display, because the user has
 * turned on VSync in the control panel. */

struct umd_vsync;

struct umd_vsync *umd_vsync_create(void); /* NULL without memory, which the other two accept */
/* To be called right before every picture. Waits for the display unless Direct3D already has. */
void umd_vsync_wait(struct umd_vsync *);
void umd_vsync_destroy(struct umd_vsync *);