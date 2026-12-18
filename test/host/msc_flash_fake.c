/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The flash disk's port (usb_msc_flash_port.h) over RAM, for the host
 * tests. See msc_flash_fake.h.
 */

#include <string.h>

#include "msc_flash_fake.h"
#include "usb_msc_flash_port.h"

#define SECTOR_SIZE     4096u
#define PAGE_SIZE       256u

static struct {
    uint8_t bytes[FAKE_FLASH_SIZE];
    uint32_t program_end;
    bool refuse_execute;
    bool fail_programs;
    bool in_execute;
    fake_flash_counts_t counts;
} fake;

void fake_flash_reset(void) {
    memset(fake.bytes, 0xFF, sizeof fake.bytes);
    fake.program_end = 64u * 1024u;
    fake.refuse_execute = false;
    fake.fail_programs = false;
    fake.in_execute = false;
    memset(&fake.counts, 0, sizeof fake.counts);
}

void fake_flash_set_program_end(uint32_t offset) {
    fake.program_end = offset;
}

void fake_flash_refuse_execute(bool refuse) {
    fake.refuse_execute = refuse;
}

void fake_flash_fail_programs(bool fail) {
    fake.fail_programs = fail;
}

uint8_t *fake_flash_bytes(uint32_t offset) {
    return fake.bytes + offset;
}

const fake_flash_counts_t *fake_flash_counts(void) {
    return &fake.counts;
}

/* ---- usb_msc_flash_port.h ---- */

uint32_t msc_flash_port_size(void) {
    return FAKE_FLASH_SIZE;
}

uint32_t msc_flash_port_program_end(void) {
    return fake.program_end;
}

const uint8_t *msc_flash_port_view(uint32_t offset) {
    return fake.bytes + offset;
}

bool msc_flash_port_execute(void (*fn)(void *), void *param) {
    if (fake.refuse_execute) {
        return false;
    }

    fake.counts.executes++;
    fake.in_execute = true;
    fn(param);
    fake.in_execute = false;

    return true;
}

void msc_flash_port_erase_sector(uint32_t offset) {
    if (!fake.in_execute) {
        fake.counts.outside_execute++;
    }

    fake.counts.erases++;
    memset(fake.bytes + offset - offset % SECTOR_SIZE, 0xFF, SECTOR_SIZE);
}

void msc_flash_port_program_page(uint32_t offset, const uint8_t *data) {
    if (!fake.in_execute) {
        fake.counts.outside_execute++;
    }

    fake.counts.pages_programmed++;

    if (fake.fail_programs) {
        return;
    }

    for (uint32_t i = 0; i < PAGE_SIZE; i++) {
        fake.bytes[offset + i] &= data[i];
    }
}

uint32_t msc_flash_port_serial(void) {
    return 0x12345678u;
}
