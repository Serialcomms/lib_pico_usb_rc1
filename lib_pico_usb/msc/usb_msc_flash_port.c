/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The flash disk's access to the chip, through the Pico SDK.
 *
 * Reads on RP2350 use the uncached, untranslated XIP window, so that the
 * disk is found at its physical offset even when the program runs from a
 * partition with address translation, and nothing stale can come from the
 * cache. RP2040 has no translation, and the SDK flushes its cache after
 * every erase and program.
 */

#include "usb_msc_flash_port.h"

#include "hardware/flash.h"
#include "pico/flash.h"
#include "pico/unique_id.h"

#define EXECUTE_TIMEOUT_MS  1000

#if PICO_RP2350
#define FLASH_VIEW_BASE     XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE
#else
#define FLASH_VIEW_BASE     XIP_BASE
#endif

extern char __flash_binary_end;

uint32_t msc_flash_port_size(void) {
    return PICO_FLASH_SIZE_BYTES;
}

/* The program's end as linked, as an offset from the start of flash. On
 * RP2350 an image run from a partition with address translation is placed
 * elsewhere in flash than this says, so the overlap check in
 * usb_msc_flash_init() does not hold for it: such an image must set
 * PICO_USB_MSC_FLASH_OFFSET clear of its partition itself. */
uint32_t msc_flash_port_program_end(void) {
    return (uint32_t) ((uintptr_t) &__flash_binary_end - XIP_BASE);
}

const uint8_t *msc_flash_port_view(uint32_t offset) {
    return (const uint8_t *) (FLASH_VIEW_BASE + offset);
}

/* flash_safe_execute() refuses (PICO_ERROR_NOT_PERMITTED) with
 * pico_multicore linked and the other core running but not set up for
 * lockout. The caller keeps the sector and tries again: going ahead with
 * only this core's interrupts off would let the other core fetch from flash
 * mid-erase. An application that launches core 1 itself must call
 * flash_safe_execute_core_init() there. Core 1 not yet launched needs
 * nothing (PICO_MULTICORE_LOCKOUT_BEFORE_CORE1_STARTED, set by
 * lib_pico_usb's CMakeLists.txt). */
bool msc_flash_port_execute(void (*fn)(void *), void *param) {
    return flash_safe_execute(fn, param, EXECUTE_TIMEOUT_MS) == PICO_OK;
}

void msc_flash_port_erase_sector(uint32_t offset) {
    flash_range_erase(offset, FLASH_SECTOR_SIZE);
}

void msc_flash_port_program_page(uint32_t offset, const uint8_t *data) {
    flash_range_program(offset, data, FLASH_PAGE_SIZE);
}

uint32_t msc_flash_port_serial(void) {
    pico_unique_board_id_t id;
    uint32_t serial = 0;

    pico_get_unique_board_id(&id);

    for (unsigned i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; i++) {
        serial = (serial << 5 | serial >> 27) ^ id.id[i];
    }

    return serial;
}
