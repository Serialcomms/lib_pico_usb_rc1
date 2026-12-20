/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host stub of pico/stdio.h for the SSH server harness: the stdio driver
 * the library registers is kept, so the harness can call it directly.
 */

#ifndef PICO_STDIO_H
#define PICO_STDIO_H

#include <stdbool.h>

#define PICO_ERROR_NO_DATA  (-3)

typedef struct stdio_driver stdio_driver_t;

void stdio_set_driver_enabled(stdio_driver_t *driver, bool enabled);

#endif
