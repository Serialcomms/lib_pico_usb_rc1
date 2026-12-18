/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * What the flash disk needs from the chip, kept apart so that the host
 * tests can put RAM behind it. usb_msc_flash_port.c is the Pico SDK one.
 */

#ifndef USB_MSC_FLASH_PORT_H
#define USB_MSC_FLASH_PORT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Bytes of flash on the board, and the first offset past the program */
uint32_t msc_flash_port_size(void);
uint32_t msc_flash_port_program_end(void);

/* Read-only view of flash at offset, current after any erase or program */
const uint8_t *msc_flash_port_view(uint32_t offset);

/* Run fn with this core's interrupts off and the other core out of flash.
 * Returns false if that could not be arranged and fn did not run. */
bool msc_flash_port_execute(void (*fn)(void *), void *param);

/* Only inside msc_flash_port_execute(). offset is sector aligned for an
 * erase, page aligned for a program; data is in RAM. */
void msc_flash_port_erase_sector(uint32_t offset);
void msc_flash_port_program_page(uint32_t offset, const uint8_t *data);

/* A number for the FAT volume serial, the same each boot */
uint32_t msc_flash_port_serial(void);

#endif /* USB_MSC_FLASH_PORT_H */
