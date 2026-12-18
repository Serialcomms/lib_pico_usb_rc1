/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Mass storage medium in onboard flash: a one-sector write-back cache in
 * front of the chip, and a FAT12 formatter for a blank disk.
 *
 * Concurrency. read() and write() run in the USB interrupt, on either
 * core; task() and everything public run in thread context. The cache's
 * identity (cached_sector) changes only under the USB spin lock, which the
 * interrupt also takes around each packet, so a packet never sees a half-
 * loaded sector. Writing back runs inside msc_flash_port_execute(), with
 * this core's interrupts off and the other core locked out, so nothing
 * touches the cache while it is programmed. dirty is set after each copy
 * into the cache: a packet that raced a write-back is written back again.
 */

#include <string.h>

#include "usb_msc_flash.h"
#include "usb_msc_flash_port.h"
#include "../core/usb_platform.h"

#define SECTOR_SIZE         USB_MSC_FLASH_SECTOR_SIZE
#define PAGE_SIZE           256u
#define BLOCKS_PER_SECTOR   (SECTOR_SIZE / USB_MSC_BLOCK_SIZE)
#define NO_SECTOR           (-1)

/* Sectors kept clear at the end of flash: SSH key, Bluetooth bank and, on
 * RP2350 with A2 support, the one RP2350-E10 writes. See usb_msc_flash.h. */
#if defined(PICO_RP2350) && PICO_RP2350 && defined(PICO_RP2350_A2_SUPPORTED) && PICO_RP2350_A2_SUPPORTED
#define RESERVED_SECTORS    4u
#else
#define RESERVED_SECTORS    3u
#endif

#define MIN_DISK_SIZE       (64u * 1024u)

#if (PICO_USB_MSC_FLASH_SIZE % SECTOR_SIZE) != 0 || PICO_USB_MSC_FLASH_SIZE < MIN_DISK_SIZE
#error "PICO_USB_MSC_FLASH_SIZE must be a multiple of 4096 and at least 64 KB"
#endif

/* ------------------------------------------------------------------------- */
/* Placement                                                                 */
/* ------------------------------------------------------------------------- */

static uint32_t disk_offset(void) {
#ifdef PICO_USB_MSC_FLASH_OFFSET
    return PICO_USB_MSC_FLASH_OFFSET;
#else
    return msc_flash_port_size() - RESERVED_SECTORS * SECTOR_SIZE - PICO_USB_MSC_FLASH_SIZE;
#endif
}

static bool disk_placement_valid(uint32_t offset) {
    return (offset % SECTOR_SIZE) == 0 && offset >= msc_flash_port_program_end()
           && offset + PICO_USB_MSC_FLASH_SIZE <= msc_flash_port_size();
}

static uint32_t sector_offset(const usb_msc_flash_t *disk, int32_t sector) {
    return disk->offset + (uint32_t) sector * SECTOR_SIZE;
}

static int32_t sector_of(uint32_t lba, uint16_t offset) {
    return (int32_t) ((lba * USB_MSC_BLOCK_SIZE + offset) / SECTOR_SIZE);
}

static uint32_t offset_in_sector(uint32_t lba, uint16_t offset) {
    return (lba * USB_MSC_BLOCK_SIZE + offset) % SECTOR_SIZE;
}

/* ------------------------------------------------------------------------- */
/* Writing back                                                              */
/* ------------------------------------------------------------------------- */

typedef struct {
    usb_msc_flash_t *disk;
    bool written;
} write_back_job_t;

typedef enum {
    WRITE_BACK_DONE,                /* written, or nothing to write */
    WRITE_BACK_REFUSED,             /* no lockout: still cached, try again */
    WRITE_BACK_LOST,                /* read back wrong: the sector was dropped */
} write_back_result_t;

/* Programming can only clear bits */
static bool programmable_without_erase(const uint8_t *flash, const uint8_t *data) {
    for (uint32_t i = 0; i < SECTOR_SIZE; i++) {
        if ((flash[i] & data[i]) != data[i]) {
            return false;
        }
    }
    return true;
}

static bool page_is_erased(const uint8_t *data) {
    for (uint32_t i = 0; i < PAGE_SIZE; i++) {
        if (data[i] != 0xFF) {
            return false;
        }
    }
    return true;
}

/* Program the pages that differ from what flash now holds */
static void program_changed_pages(usb_msc_flash_t *disk, uint32_t offset, const uint8_t *flash) {
    for (uint32_t page = 0; page < SECTOR_SIZE; page += PAGE_SIZE) {
        const uint8_t *data = disk->cache + page;

        if (memcmp(flash + page, data, PAGE_SIZE) == 0 || page_is_erased(data)) {
            continue;
        }

        msc_flash_port_program_page(offset + page, data);
        disk->stats.pages_programmed++;
    }
}

/* Inside msc_flash_port_execute(): the interrupt cannot run, on either
 * core, so the cache holds still */
static void write_back_locked(void *param) {
    write_back_job_t *job = param;
    usb_msc_flash_t *disk = job->disk;
    uint32_t offset = sector_offset(disk, disk->cached_sector);
    const uint8_t *flash = msc_flash_port_view(offset);

    if (memcmp(flash, disk->cache, SECTOR_SIZE) == 0) {
        disk->stats.unchanged++;
    } else if (programmable_without_erase(flash, disk->cache)) {
        disk->stats.program_only++;
        program_changed_pages(disk, offset, flash);
    } else {
        disk->stats.erases++;
        msc_flash_port_erase_sector(offset);
        program_changed_pages(disk, offset, flash);
    }

    job->written = memcmp(flash, disk->cache, SECTOR_SIZE) == 0;
    disk->dirty = false;
}

static void drop_cache(usb_msc_flash_t *disk) {
    uint32_t state = usb_lock_enter();

    disk->cached_sector = NO_SECTOR;
    disk->dirty = false;
    usb_lock_exit(state);
}

static write_back_result_t write_back(usb_msc_flash_t *disk) {
    write_back_job_t job = { .disk = disk, .written = false };

    if (!disk->dirty || disk->cached_sector == NO_SECTOR) {
        return WRITE_BACK_DONE;
    }

    disk->stats.write_backs++;

    /* No lockout to be had (the other core not set up for it): nothing was
     * written, so the sector stays dirty for another try */
    if (!msc_flash_port_execute(write_back_locked, &job)) {
        disk->stats.lockouts_refused++;
        return WRITE_BACK_REFUSED;
    }

    /* Written and read back wrong: the flash is at fault, and trying again
     * would hold the host's next write for ever. The sector is dropped; the
     * caller reports the error. */
    if (!job.written) {
        disk->stats.write_errors++;
        drop_cache(disk);
        return WRITE_BACK_LOST;
    }

    return WRITE_BACK_DONE;
}

static bool write_back_ok(usb_msc_flash_t *disk) {
    return write_back(disk) == WRITE_BACK_DONE;
}

/* The old sector is clean: forget it under the lock, so the interrupt
 * reads flash meanwhile, then fill the cache and claim the new one */
static void load_sector(usb_msc_flash_t *disk, int32_t sector) {
    uint32_t state = usb_lock_enter();

    disk->cached_sector = NO_SECTOR;
    usb_lock_exit(state);

    memcpy(disk->cache, msc_flash_port_view(sector_offset(disk, sector)), SECTOR_SIZE);
    disk->stats.loads++;

    state = usb_lock_enter();
    disk->cached_sector = sector;
    usb_lock_exit(state);
}

/* ------------------------------------------------------------------------- */
/* Medium callbacks                                                          */
/* ------------------------------------------------------------------------- */

static bool flash_read(void *context, uint32_t lba, uint16_t offset, uint8_t *buf, uint16_t len) {
    usb_msc_flash_t *disk = context;
    int32_t sector = sector_of(lba, offset);
    uint32_t within = offset_in_sector(lba, offset);
    uint32_t state = usb_lock_enter();

    if (sector == disk->cached_sector) {
        memcpy(buf, disk->cache + within, len);
    } else {
        memcpy(buf, msc_flash_port_view(sector_offset(disk, sector) + within), len);
    }

    usb_lock_exit(state);
    return true;
}

static usb_msc_io_t flash_write(void *context, uint32_t lba, uint16_t offset, const uint8_t *data, uint16_t len) {
    usb_msc_flash_t *disk = context;
    int32_t sector = sector_of(lba, offset);
    uint32_t state = usb_lock_enter();

    if (sector != disk->cached_sector) {
        disk->wanted_sector = sector;
        usb_lock_exit(state);
        return USB_MSC_IO_BUSY;
    }

    memcpy(disk->cache + offset_in_sector(lba, offset), data, len);
    disk->dirty = true;
    usb_lock_exit(state);

    return USB_MSC_IO_DONE;
}

/* Bring in the sector a write is waiting for, writing back the old one.
 * Refused, the write stays held and asks again. */
static write_back_result_t serve_wanted_sector(usb_msc_flash_t *disk) {
    int32_t wanted = disk->wanted_sector;
    write_back_result_t result;

    if (wanted == NO_SECTOR) {
        return WRITE_BACK_DONE;
    }

    disk->wanted_sector = NO_SECTOR;

    if (wanted == disk->cached_sector) {
        return WRITE_BACK_DONE;
    }

    result = write_back(disk);
    if (result != WRITE_BACK_REFUSED) {
        load_sector(disk, wanted);
    }

    return result;
}

/* The worker's write-backs: a lost one is remembered for write_lost() */
static bool worker_write_back_ok(usb_msc_flash_t *disk, write_back_result_t result) {
    if (result == WRITE_BACK_LOST) {
        disk->write_lost = true;
    }
    return result == WRITE_BACK_DONE;
}

static bool flash_task(void *context, bool flush) {
    usb_msc_flash_t *disk = context;
    bool ok = worker_write_back_ok(disk, serve_wanted_sector(disk));

    if (flush && !worker_write_back_ok(disk, write_back(disk))) {
        ok = false;
    }

    return ok;
}

static bool flash_clean(void *context) {
    const usb_msc_flash_t *disk = context;

    return !disk->dirty;
}

static bool flash_write_lost(void *context) {
    usb_msc_flash_t *disk = context;
    bool lost = disk->write_lost;

    disk->write_lost = false;
    return lost;
}

static const usb_msc_medium_ops_t flash_ops = {
    .read = flash_read,
    .write = flash_write,
    .task = flash_task,
    .clean = flash_clean,
    .write_lost = flash_write_lost,
};

/* ------------------------------------------------------------------------- */
/* FAT12                                                                     */
/* ------------------------------------------------------------------------- */

#define FAT_RESERVED_BLOCKS     1u
#define FAT_COUNT               2u
#define FAT12_MAX_CLUSTERS      4084u
#define FAT_MEDIA               0xF8
#define DIR_ENTRY_SIZE          32u
#define ATTR_VOLUME_ID          0x08

typedef struct {
    uint32_t blocks;
    uint32_t blocks_per_cluster;
    uint32_t root_entries;
    uint32_t root_blocks;
    uint32_t fat_blocks;
} fat_layout_t;

static uint32_t fat12_blocks_for(uint32_t clusters) {
    uint32_t bytes = ((clusters + 2) * 3 + 1) / 2;

    return (bytes + USB_MSC_BLOCK_SIZE - 1) / USB_MSC_BLOCK_SIZE;
}

static uint32_t clusters_in(const fat_layout_t *layout) {
    uint32_t meta = FAT_RESERVED_BLOCKS + FAT_COUNT * layout->fat_blocks + layout->root_blocks;

    return (layout->blocks - meta) / layout->blocks_per_cluster;
}

/* Smallest cluster that keeps FAT12 under its cluster limit, and FATs just
 * big enough for the clusters that leaves */
static void plan_fat12(uint32_t blocks, fat_layout_t *layout) {
    layout->blocks = blocks;
    layout->root_entries = blocks >= 1024 ? 512 : 64;
    layout->root_blocks = layout->root_entries * DIR_ENTRY_SIZE / USB_MSC_BLOCK_SIZE;
    layout->blocks_per_cluster = 1;
    layout->fat_blocks = 1;

    for (;;) {
        uint32_t needed = fat12_blocks_for(clusters_in(layout));

        if (needed != layout->fat_blocks) {
            layout->fat_blocks = needed;
            continue;
        }

        if (clusters_in(layout) <= FAT12_MAX_CLUSTERS) {
            return;
        }

        layout->blocks_per_cluster *= 2;
    }
}

static void put_le16(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t) value;
    p[1] = (uint8_t) (value >> 8);
}

static void put_le32(uint8_t *p, uint32_t value) {
    put_le16(p, value);
    put_le16(p + 2, value >> 16);
}

static void copy_label(uint8_t *dest) {
    const char *label = PICO_USB_MSC_FLASH_LABEL;
    size_t len = strlen(label);

    memset(dest, ' ', 11);
    memcpy(dest, label, len < 11 ? len : 11);
}

static void write_boot_block(uint8_t *b, const fat_layout_t *layout) {
    static const uint8_t jump[3] = { 0xEB, 0x3C, 0x90 };

    memcpy(b, jump, sizeof jump);
    memcpy(b + 3, "MSWIN4.1", 8);
    put_le16(b + 11, USB_MSC_BLOCK_SIZE);
    b[13] = (uint8_t) layout->blocks_per_cluster;
    put_le16(b + 14, FAT_RESERVED_BLOCKS);
    b[16] = FAT_COUNT;
    put_le16(b + 17, layout->root_entries);
    put_le16(b + 19, layout->blocks < 0x10000 ? layout->blocks : 0);
    b[21] = FAT_MEDIA;
    put_le16(b + 22, layout->fat_blocks);
    put_le16(b + 24, 32);                   /* sectors per track */
    put_le16(b + 26, 2);                    /* heads */
    put_le32(b + 32, layout->blocks < 0x10000 ? 0 : layout->blocks);
    b[36] = 0x80;                           /* drive number */
    b[38] = 0x29;                           /* extended boot signature */
    put_le32(b + 39, msc_flash_port_serial());
    copy_label(b + 43);
    memcpy(b + 54, "FAT12   ", 8);
    b[510] = 0x55;
    b[511] = 0xAA;
}

static void write_fat_start(uint8_t *b) {
    b[0] = FAT_MEDIA;
    b[1] = 0xFF;
    b[2] = 0xFF;
}

static void write_label_entry(uint8_t *b) {
    copy_label(b);
    b[11] = ATTR_VOLUME_ID;
}

/* Build block lba of an empty file system, if it lies in the metadata;
 * everything else is zero */
static void build_fat_block(uint8_t *b, uint32_t lba, const fat_layout_t *layout) {
    uint32_t fat2 = FAT_RESERVED_BLOCKS + layout->fat_blocks;
    uint32_t root = FAT_RESERVED_BLOCKS + FAT_COUNT * layout->fat_blocks;

    if (lba == 0) {
        write_boot_block(b, layout);
    } else if (lba == FAT_RESERVED_BLOCKS || lba == fat2) {
        write_fat_start(b);
    } else if (lba == root) {
        write_label_entry(b);
    }
}

static uint32_t metadata_blocks(const fat_layout_t *layout) {
    return FAT_RESERVED_BLOCKS + FAT_COUNT * layout->fat_blocks + layout->root_blocks;
}

/* Thread context, medium out of the host's hands */
static bool format_sector(usb_msc_flash_t *disk, int32_t sector, const fat_layout_t *layout) {
    uint32_t state = usb_lock_enter();

    disk->cached_sector = sector;
    memset(disk->cache, 0, SECTOR_SIZE);

    for (uint32_t i = 0; i < BLOCKS_PER_SECTOR; i++) {
        uint32_t lba = (uint32_t) sector * BLOCKS_PER_SECTOR + i;

        build_fat_block(disk->cache + i * USB_MSC_BLOCK_SIZE, lba, layout);
    }

    disk->dirty = true;
    usb_lock_exit(state);

    return write_back_ok(disk);
}

static bool format_fat12(usb_msc_flash_t *disk) {
    fat_layout_t layout;
    uint32_t sectors;

    plan_fat12(disk->size / USB_MSC_BLOCK_SIZE, &layout);
    sectors = (metadata_blocks(&layout) + BLOCKS_PER_SECTOR - 1) / BLOCKS_PER_SECTOR;

    for (uint32_t sector = 0; sector < sectors; sector++) {
        if (!format_sector(disk, (int32_t) sector, &layout)) {
            return false;
        }
    }

    drop_cache(disk);
    return true;
}

static bool first_block_blank(const usb_msc_flash_t *disk) {
    const uint8_t *block = msc_flash_port_view(disk->offset);

    for (uint32_t i = 0; i < USB_MSC_BLOCK_SIZE; i++) {
        if (block[i] != 0xFF) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

bool usb_msc_flash_init(usb_msc_flash_t *disk) {
    uint32_t offset = disk_offset();

    memset(disk, 0, sizeof(*disk));
    disk->cached_sector = NO_SECTOR;
    disk->wanted_sector = NO_SECTOR;
    usb_lock_init();

    if (!disk_placement_valid(offset)) {
        return false;
    }

    disk->offset = offset;
    disk->size = PICO_USB_MSC_FLASH_SIZE;

    if (PICO_USB_MSC_FLASH_FORMAT_IF_BLANK && first_block_blank(disk)) {
        disk->formatted = format_fat12(disk);
    }

    return true;
}

void usb_msc_flash_medium(usb_msc_flash_t *disk, usb_msc_medium_t *medium) {
    medium->ops = disk->size != 0 ? &flash_ops : NULL;
    medium->context = disk;
    medium->block_count = disk->size / USB_MSC_BLOCK_SIZE;
    medium->read_only = PICO_USB_MSC_FLASH_READ_ONLY;
}

bool usb_msc_flash_format(usb_msc_flash_t *disk) {
    if (disk->size == 0) {
        return false;
    }

    drop_cache(disk);
    disk->wanted_sector = NO_SECTOR;

    return format_fat12(disk);
}

/* ------------------------------------------------------------------------- */
/* Block access from the device itself                                       */
/* ------------------------------------------------------------------------- */

static bool block_valid(const usb_msc_flash_t *disk, uint32_t lba) {
    return disk->size != 0 && lba < disk->size / USB_MSC_BLOCK_SIZE;
}

bool usb_msc_flash_read_block(usb_msc_flash_t *disk, uint32_t lba, uint8_t *buf) {
    if (!block_valid(disk, lba)) {
        return false;
    }

    return flash_read(disk, lba, 0, buf, USB_MSC_BLOCK_SIZE);
}

/* The sector goes through the cache, as a host write does: the old one is
 * written back first if it was dirty */
bool usb_msc_flash_write_block(usb_msc_flash_t *disk, uint32_t lba, const uint8_t *data) {
    int32_t sector = sector_of(lba, 0);

    if (!block_valid(disk, lba)) {
        return false;
    }

    if (sector != disk->cached_sector) {
        if (!write_back_ok(disk)) {
            return false;
        }
        load_sector(disk, sector);
    }

    return flash_write(disk, lba, 0, data, USB_MSC_BLOCK_SIZE) == USB_MSC_IO_DONE;
}

bool usb_msc_flash_flush(usb_msc_flash_t *disk) {
    return write_back_ok(disk);
}

bool usb_msc_flash_was_formatted(const usb_msc_flash_t *disk) {
    return disk->formatted;
}

uint32_t usb_msc_flash_offset(const usb_msc_flash_t *disk) {
    return disk->offset;
}

uint32_t usb_msc_flash_size(const usb_msc_flash_t *disk) {
    return disk->size;
}

const usb_msc_flash_stats_t *usb_msc_flash_get_stats(const usb_msc_flash_t *disk) {
    return &disk->stats;
}
