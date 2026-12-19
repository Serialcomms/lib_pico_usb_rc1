/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host stub of pico/stdio/driver.h: the fields the SSH console's driver
 * sets.
 */

#ifndef PICO_STDIO_DRIVER_H
#define PICO_STDIO_DRIVER_H

#include "pico/stdio.h"

struct stdio_driver {
    void (*out_chars)(const char *buf, int len);
    void (*out_flush)(void);
    int (*in_chars)(char *buf, int len);
};

#endif
