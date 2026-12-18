/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host test stub: lets the real Pico SDK hardware/structs/usb*.h headers be
 * included on a PC. The register and DPRAM "addresses" point at RAM arrays
 * in usb_host_mock.c, with set / clear aliases mapped to shadow copies.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <assert.h>

typedef volatile uint32_t io_rw_32;
typedef const volatile uint32_t io_ro_32;
typedef volatile uint32_t io_wo_32;
typedef volatile uint16_t io_rw_16;
typedef const volatile uint16_t io_ro_16;
typedef volatile uint16_t io_wo_16;
typedef volatile uint8_t io_rw_8;
typedef const volatile uint8_t io_ro_8;
typedef volatile uint8_t io_wo_8;

#define _REG_(x)
#define _u(x) x##u
#define static_assert _Static_assert

extern uint8_t mock_usb_regs[];
extern uint8_t mock_usb_dpram[];

#define MOCK_REGS_SIZE          0x1000
#define MOCK_ALIAS_SET_OFFSET   0x2000
#define MOCK_ALIAS_CLR_OFFSET   0x3000

#define USBCTRL_REGS_BASE   ((uintptr_t) mock_usb_regs)
#define USBCTRL_DPRAM_BASE  ((uintptr_t) mock_usb_dpram)

static inline void *hw_set_alias_untyped(volatile void *addr) {
    return (uint8_t *) addr + MOCK_ALIAS_SET_OFFSET;
}

static inline void *hw_clear_alias_untyped(volatile void *addr) {
    return (uint8_t *) addr + MOCK_ALIAS_CLR_OFFSET;
}
