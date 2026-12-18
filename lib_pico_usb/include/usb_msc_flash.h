/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * A mass storage medium in the board's own flash (pico_usb_msc_flash).
 *
 * Placement, from the end of flash:
 *
 *   RP2350 with A2 support   1 sector   left alone: RP2350-E10, a UF2
 *                                       download on A2 silicon writes here
 *   all                      2 sectors  Bluetooth storage (BTstack bank)
 *                            1 sector   SSH host key (pico_usb_ncm_sshd)
 *                            the disk   PICO_USB_MSC_FLASH_SIZE, 512 KB by
 *                                       default, ending at the key sector
 *
 * so the disk survives UF2 firmware updates as long as the program stays
 * below it; usb_msc_flash_init() refuses a disk that overlaps the program.
 * That check uses the program's end as linked, so it assumes the image is
 * not run from an RP2350 partition with address translation; such an image
 * must place the disk clear of its partitions with PICO_USB_MSC_FLASH_OFFSET.
 *
 * Writes go through one 4 KB sector held in RAM. A write to another
 * sector, an idle spell of PICO_USB_MSC_IDLE_FLUSH_MS, SYNCHRONIZE CACHE,
 * an eject or an orderly disconnect writes it back, from the mass storage
 * driver's async context worker:
 * left alone if unchanged, programmed without an erase if only 1 bits
 * become 0, otherwise erased and programmed.
 *
 * Writing back stops this core's interrupts for the erase, 45 ms typical
 * and 400 ms at worst for a W25Q-type part; the host is NAKed meanwhile.
 * The other core is kept out of flash through flash_safe_execute(): if it
 * runs code (core 1 launched by the application), it must have called
 * flash_safe_execute_core_init() first, or nothing is written. A USB
 * interrupt on core 1 (usb_device_init_on_core1()) is set up for this
 * already. A write-back refused for want of the lockout keeps the sector to
 * try again, and a SYNCHRONIZE CACHE meanwhile fails. One that reads back
 * wrong drops the sector: the command waiting for it, if any, fails with a
 * write error, and otherwise - a write-back on a move to another sector or
 * after an idle spell - the host is told on its next command, as a
 * deferred error (usb_msc.h).
 */

#ifndef PICO_USB_MSC_FLASH_H
#define PICO_USB_MSC_FLASH_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_msc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USB_MSC_FLASH_SECTOR_SIZE   4096u

typedef struct {
    uint32_t write_backs;           /* sectors written back */
    uint32_t unchanged;             /* ... already as they were in flash */
    uint32_t program_only;          /* ... needing no erase */
    uint32_t erases;
    uint32_t pages_programmed;      /* 256 bytes each */
    uint32_t loads;                 /* sectors read into the cache */
    uint32_t write_errors;          /* read back wrong: the sector was dropped */
    uint32_t lockouts_refused;      /* no flash_safe_execute(): kept, tried again */
} usb_msc_flash_stats_t;

/* Private: do not access the members directly */
typedef struct {
    uint32_t offset;                    /* from the start of flash */
    uint32_t size;
    uint8_t cache[USB_MSC_FLASH_SECTOR_SIZE];
    volatile int32_t cached_sector;     /* -1 for none */
    volatile int32_t wanted_sector;     /* a write waits for it; -1 for none */
    volatile bool dirty;
    bool formatted;                     /* formatted by usb_msc_flash_init() */
    bool write_lost;                    /* the worker dropped a sector; see write_lost() */
    usb_msc_flash_stats_t stats;
} usb_msc_flash_t;

/* Check the disk lies clear of the program and, if
 * PICO_USB_MSC_FLASH_FORMAT_IF_BLANK and it is blank, format it FAT12.
 * Thread context, before usb_device_init() or with the disk ejected.
 * Returns false, leaving no medium, if the disk overlaps the program. */
bool usb_msc_flash_init(usb_msc_flash_t *disk);

/* The medium to hand to usb_msc_insert() */
void usb_msc_flash_medium(usb_msc_flash_t *disk, usb_msc_medium_t *medium);

/* Write an empty FAT12 file system: boot block, FATs and root directory.
 * Old file data stays in the data area, unreachable. Thread context, with
 * the disk ejected (usb_msc_eject()). */
bool usb_msc_flash_format(usb_msc_flash_t *disk);

/* Block access for the device's own use - a file system, say - through
 * the same sector cache the host's writes use. Thread context, with the
 * disk out of the host's hands (usb_msc_eject()), or never inserted: the
 * host and the device must not write it at the same time, and the host
 * caches what it has read. read_block() and write_block() move one 512
 * byte block; flush() writes the cached sector back. Each returns false
 * on a bad block number or a failed write-back. */
bool usb_msc_flash_read_block(usb_msc_flash_t *disk, uint32_t lba, uint8_t *buf);
bool usb_msc_flash_write_block(usb_msc_flash_t *disk, uint32_t lba, const uint8_t *data);
bool usb_msc_flash_flush(usb_msc_flash_t *disk);

/* Formatted by usb_msc_flash_init() because it was blank */
bool usb_msc_flash_was_formatted(const usb_msc_flash_t *disk);

uint32_t usb_msc_flash_offset(const usb_msc_flash_t *disk);
uint32_t usb_msc_flash_size(const usb_msc_flash_t *disk);

const usb_msc_flash_stats_t *usb_msc_flash_get_stats(const usb_msc_flash_t *disk);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_MSC_FLASH_H */
