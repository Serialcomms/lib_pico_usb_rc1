/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * RAM standing in for the board's flash behind the flash disk
 * (lib_pico_usb/msc/usb_msc_flash_port.h), with NOR rules - an erase sets a
 * sector to 0xFF, programming only clears bits - and faults to inject.
 */

#ifndef MSC_FLASH_FAKE_H
#define MSC_FLASH_FAKE_H

#include <stdint.h>
#include <stdbool.h>

#ifndef FAKE_FLASH_SIZE
#define FAKE_FLASH_SIZE         (1024u * 1024u)
#endif

typedef struct {
    uint32_t erases;
    uint32_t pages_programmed;
    uint32_t executes;
    uint32_t outside_execute;       /* erase / program not inside execute: a bug */
} fake_flash_counts_t;

/* Every byte 0xFF, program end at 64 KB, no faults, counts zeroed */
void fake_flash_reset(void);

void fake_flash_set_program_end(uint32_t offset);
void fake_flash_refuse_execute(bool refuse);   /* lockout cannot be had */
void fake_flash_fail_programs(bool fail);      /* programs leave flash unchanged */

uint8_t *fake_flash_bytes(uint32_t offset);
const fake_flash_counts_t *fake_flash_counts(void);

#endif /* MSC_FLASH_FAKE_H */
