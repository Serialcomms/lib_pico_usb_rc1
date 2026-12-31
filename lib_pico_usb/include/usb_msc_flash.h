/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_msc_flash.h
 *  \defgroup pico_usb_msc_flash pico_usb_msc_flash
 *  \ingroup pico_usb
 *
 * \brief A mass storage medium in the board's own flash
 *
 * Placement, from the end of flash:
 *
 * \verbatim
 *   RP2350 with A2 support   1 sector   left alone: RP2350-E10, a UF2
 *                                       download on A2 silicon writes here
 *   all                      2 sectors  Bluetooth storage (BTstack bank)
 *                            1 sector   SSH host key (pico_usb_ncm_sshd)
 *                            the disk   PICO_USB_MSC_FLASH_SIZE, 512 KB by
 *                                       default, ending at the key sector
 * \endverbatim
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

#define USB_MSC_FLASH_SECTOR_SIZE   4096u   /*!< Bytes in a flash sector, the unit erased and cached */

/*! \brief Counters since usb_msc_flash_init(), read with usb_msc_flash_get_stats()
 *  \ingroup pico_usb_msc_flash
 */
typedef struct {
    uint32_t write_backs;           /*!< Sectors written back */
    uint32_t unchanged;             /*!< ... already as they were in flash */
    uint32_t program_only;          /*!< ... needing no erase */
    uint32_t erases;
    uint32_t pages_programmed;      /*!< 256 bytes each */
    uint32_t loads;                 /*!< Sectors read into the cache */
    uint32_t write_errors;          /*!< Read back wrong: the sector was dropped */
    uint32_t lockouts_refused;      /*!< No flash_safe_execute(): kept, tried again */
} usb_msc_flash_stats_t;

/*! \brief One flash disk
 *  \ingroup pico_usb_msc_flash
 *
 * Private: do not access the members directly.
 */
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

/*! \brief Initialise the disk
 *  \ingroup pico_usb_msc_flash
 *
 * Checks the disk lies clear of the program and, if
 * PICO_USB_MSC_FLASH_FORMAT_IF_BLANK and it is blank, formats it FAT12.
 * Thread context, before usb_device_init() or with the disk ejected.
 *
 * \param disk The disk; cleared here
 * \return false, leaving no medium, if the disk overlaps the program
 */
bool usb_msc_flash_init(usb_msc_flash_t *disk);

/*! \brief The medium to hand to usb_msc_insert()
 *  \ingroup pico_usb_msc_flash
 *
 * \param disk The disk, after usb_msc_flash_init()
 * \param medium Filled in
 */
void usb_msc_flash_medium(usb_msc_flash_t *disk, usb_msc_medium_t *medium);

/*! \brief Write an empty FAT12 file system: boot block, FATs and root directory
 *  \ingroup pico_usb_msc_flash
 *
 * Old file data stays in the data area, unreachable. Thread context, with
 * the disk ejected (usb_msc_eject()).
 *
 * \param disk The disk
 * \return false if usb_msc_flash_init() failed or a sector could not be written
 */
bool usb_msc_flash_format(usb_msc_flash_t *disk);

/*! \brief Read one 512 byte block, for the device's own use
 *  \ingroup pico_usb_msc_flash
 *
 * Block access for the device's own use - a file system, say - through
 * the same sector cache the host's writes use. Thread context, with the
 * disk out of the host's hands (usb_msc_eject()), or never inserted: the
 * host and the device must not write it at the same time, and the host
 * caches what it has read.
 *
 * \param disk The disk
 * \param lba Block number
 * \param buf Where to put the block: USB_MSC_BLOCK_SIZE bytes
 * \return false on a bad block number
 */
bool usb_msc_flash_read_block(usb_msc_flash_t *disk, uint32_t lba, uint8_t *buf);

/*! \brief Write one 512 byte block, for the device's own use
 *  \ingroup pico_usb_msc_flash
 *
 * Goes to the cached sector: usb_msc_flash_flush() writes it back. Same
 * conditions as usb_msc_flash_read_block().
 *
 * \param disk The disk
 * \param lba Block number
 * \param data The block: USB_MSC_BLOCK_SIZE bytes
 * \return false on a bad block number or a failed write-back
 */
bool usb_msc_flash_write_block(usb_msc_flash_t *disk, uint32_t lba, const uint8_t *data);

/*! \brief Write the cached sector back, for the device's own use
 *  \ingroup pico_usb_msc_flash
 *
 * Same conditions as usb_msc_flash_read_block().
 *
 * \param disk The disk
 * \return false on a failed write-back
 */
bool usb_msc_flash_flush(usb_msc_flash_t *disk);

/*! \brief Whether usb_msc_flash_init() formatted the disk
 *  \ingroup pico_usb_msc_flash
 *
 * \param disk The disk
 * \return true if it was formatted by usb_msc_flash_init() because it was blank
 */
bool usb_msc_flash_was_formatted(const usb_msc_flash_t *disk);

/*! \brief Where the disk starts
 *  \ingroup pico_usb_msc_flash
 *
 * \param disk The disk
 * \return Bytes from the start of flash; 0 if usb_msc_flash_init() failed
 */
uint32_t usb_msc_flash_offset(const usb_msc_flash_t *disk);

/*! \brief The disk's size
 *  \ingroup pico_usb_msc_flash
 *
 * \param disk The disk
 * \return Bytes; 0 if usb_msc_flash_init() failed
 */
uint32_t usb_msc_flash_size(const usb_msc_flash_t *disk);

/*! \brief The disk's counters
 *  \ingroup pico_usb_msc_flash
 *
 * \param disk The disk
 * \return Counters since usb_msc_flash_init(); never NULL
 */
const usb_msc_flash_stats_t *usb_msc_flash_get_stats(const usb_msc_flash_t *disk);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_MSC_FLASH_H */
