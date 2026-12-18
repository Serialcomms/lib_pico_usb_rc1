/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host key storage in one sector of the board's flash.
 *
 * Placement, from the end of flash, mirroring pico/btstack_flash_bank.h:
 *
 *   RP2350 with A2 support   last sector left alone (RP2350-E10: a UF2
 *                            download on A2 silicon also writes there),
 *                            then two sectors of Bluetooth storage, then
 *                            this one
 *   otherwise                two sectors of Bluetooth storage, then this
 *
 * so that neither a pico_w application's BTstack bank nor the E10
 * workaround overwrites the key. A UF2 download does not erase sectors it
 * has no data for, so the key survives firmware updates.
 *
 * Writing goes through flash_safe_execute(), which keeps the other core
 * out of flash if it has been set up for that (flash_safe_execute_core_init
 * or multicore_lockout_victim_init). With pico_multicore linked it refuses
 * (PICO_ERROR_NOT_PERMITTED) when core 1 has not been set up, which is also
 * the case before core 1 is launched at all. Then core 1 is still in the
 * boot ROM, out of flash, so this core's interrupts are all that need
 * stopping: hence usb_ncm_sshd_init() before multicore_launch_core1().
 */

#include "sshd_internal.h"

#include "hardware/flash.h"
#include "hardware/irq.h"
#include "hardware/regs/intctrl.h"
#include "hardware/sync.h"
#include "pico/flash.h"

#include <string.h>

#ifndef PICO_USB_NCM_SSHD_KEY_OFFSET
#if PICO_RP2350 && PICO_RP2350_A2_SUPPORTED
#define PICO_USB_NCM_SSHD_KEY_OFFSET    (PICO_FLASH_SIZE_BYTES - 4u * FLASH_SECTOR_SIZE)
#else
#define PICO_USB_NCM_SSHD_KEY_OFFSET    (PICO_FLASH_SIZE_BYTES - 3u * FLASH_SECTOR_SIZE)
#endif
#endif

#if (PICO_USB_NCM_SSHD_KEY_OFFSET % FLASH_SECTOR_SIZE) != 0
#error "PICO_USB_NCM_SSHD_KEY_OFFSET must be a multiple of FLASH_SECTOR_SIZE"
#endif

#define FLASH_WRITE_TIMEOUT_MS  1000

extern char __flash_binary_end;

static const uint8_t *sector_address(void) {
    return (const uint8_t *) (XIP_BASE + PICO_USB_NCM_SSHD_KEY_OFFSET);
}

/* A key sector inside the program would be erased by, or erase, the code */
static bool sector_clear_of_program(void) {
    return (uintptr_t) &__flash_binary_end <= (uintptr_t) sector_address();
}

const uint8_t *sshd_storage_read(void) {
    return sector_clear_of_program() ? sector_address() : NULL;
}

static void erase_and_program(void *record) {
    flash_range_erase(PICO_USB_NCM_SSHD_KEY_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(PICO_USB_NCM_SSHD_KEY_OFFSET, record, SSHD_STORAGE_SIZE);
}

/* Core 1 not set up for lockout, so not launched (see above) */
static void erase_and_program_single_core(void *record) {
    uint32_t state = save_and_disable_interrupts();

    erase_and_program(record);
    restore_interrupts_from_disabled(state);
}

static bool write_page(uint8_t *page) {
    int rc = flash_safe_execute(erase_and_program, page, FLASH_WRITE_TIMEOUT_MS);

    if (rc == PICO_ERROR_NOT_PERMITTED) {
        erase_and_program_single_core(page);
        rc = PICO_OK;
    }

    return rc == PICO_OK;
}

bool sshd_storage_write(const uint8_t record[SSHD_STORAGE_SIZE]) {
    static uint8_t page[SSHD_STORAGE_SIZE];
    bool written;

    /* FLASH_PAGE_SIZE is 256: the record is exactly one page */
    _Static_assert(SSHD_STORAGE_SIZE == FLASH_PAGE_SIZE, "record must be one flash page");

    if (!sector_clear_of_program() || irq_is_enabled(USBCTRL_IRQ)) {
        return false;
    }

    /* Programmed from RAM: the source cannot be in flash while XIP is off */
    memcpy(page, record, sizeof page);
    written = write_page(page);
    memset(page, 0, sizeof page);

    return written && memcmp(sector_address(), record, SSHD_STORAGE_SIZE) == 0;
}
