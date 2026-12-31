/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Internal: shared state and the functions the core modules call on each
 * other. Nothing here is part of the public API.
 */

#ifndef PICO_USB_INTERNAL_H
#define PICO_USB_INTERNAL_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_config.h"
#include "usb_std.h"
#include "usb_device.h"
#include "usb_endpoint.h"
#include "usb_class.h"
#include "usb_platform.h"

/* ------------------------------------------------------------------------- */
/* Hardware constants                                                        */
/* ------------------------------------------------------------------------- */

#define USB_HW_ENDPOINT_COUNT       16
#define USB_HW_BUFFER_SIZE          64      /* one hardware buffer, full speed */
#define USB_HW_EP0_MAX_PACKET       64

/* Cycles needed between a buffer control write that clears AVAILABLE and
 * the one that sets it (datasheet 4.1.2.5.1, concurrent access). The
 * datasheet's 12 clk_sys cycles stand for 3 clk_usb cycles at the stock
 * clocks (48 MHz USB, 125-150 MHz system); a faster clk_sys needs more, so
 * usb_hw_init() works the figure out from the clocks actually running and
 * never uses less than 12. */
#define USB_HW_BUFFER_CONTROL_DELAY_MIN_CYCLES  12
#define USB_HW_BUFFER_CONTROL_USB_CYCLES        3

extern uint32_t usb_hw_buffer_control_delay_cycles;
#define USB_HW_BUFFER_CONTROL_DELAY_CYCLES  usb_hw_buffer_control_delay_cycles

/* Bits of one 16-bit half of a buffer control register */
#define USB_BUF_LEN_MASK            0x03FF
#define USB_BUF_AVAILABLE           0x0400
#define USB_BUF_STALL               0x0800
#define USB_BUF_RESET_SELECTOR      0x1000  /* only meaningful in the low half */
#define USB_BUF_DATA1               0x2000
#define USB_BUF_LAST                0x4000
#define USB_BUF_FULL                0x8000

/* ------------------------------------------------------------------------- */
/* Copying to and from the USB DPRAM                                         */
/* ------------------------------------------------------------------------- */

/* memcpy() may use unaligned 16 / 32-bit accesses. The DPRAM is device
 * memory, where those fault on the RP2350 (the RP2040's Cortex-M0+ never
 * makes them, so it is unaffected). Copy a byte at a time instead;
 * volatile stops the compiler widening the accesses again. Packets are at
 * most 64 bytes, so the cost is small. */
static inline void usb_dpram_write(uint8_t *dpram, const uint8_t *src, uint16_t len) {
    volatile uint8_t *dst = dpram;

    while (len-- > 0) {
        *dst++ = *src++;
    }
}

static inline void usb_dpram_read(uint8_t *dst, const uint8_t *dpram, uint16_t len) {
    const volatile uint8_t *src = dpram;

    while (len-- > 0) {
        *dst++ = *src++;
    }
}

/* ------------------------------------------------------------------------- */
/* Endpoints                                                                 */
/* ------------------------------------------------------------------------- */

struct usb_endpoint {
    uint8_t  address;
    uint8_t  transfer_type;
    uint16_t max_packet_size;
    bool     open;
    bool     halted;
    uint8_t  owner_class;               /* index into usb_device.classes, 0xFF = none */
    uint8_t  buffer_count;              /* 1 or 2 hardware buffers */
    uint8_t  next_buffer;               /* buffer the hardware completes next */
    bool     next_data1;                /* data toggle for the next packet */
    bool     select_buffer0;            /* next arm of buffer 0 resets the selector */
    bool     armed[2];                  /* buffer handed to the hardware */
    uint16_t pending_len[2];            /* IN: length queued but delayed by E15 */
    bool     pending[2];
    bool     out_held;                  /* OUT: owner has not released next_buffer */
    uint8_t  out_kept;                  /* OUT: packets kept across a clear-halt, nothing armed */
    uint8_t  out_kept_first;            /* buffer holding the oldest of them */
    uint16_t out_kept_len[2];
    volatile bool service_requested;    /* IN: owner wants in_ready() */
    volatile bool resume_requested;     /* OUT: owner wants the held packet re-offered */

    io_rw_32 *endpoint_control;         /* NULL for endpoint 0 */
    io_rw_16 *buffer_control;           /* low half; high half is [1] */
    uint8_t  *dpram;                    /* buffer 0; buffer 1 is 64 bytes on */
    uint16_t dpram_bytes;               /* allocated size, so a reopen can reuse it */

    usb_endpoint_handler_t handler;
    void *context;
};

/* ------------------------------------------------------------------------- */
/* Class instances                                                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    const usb_class_driver_t *driver;
    void *instance;
    uint8_t first_interface;
} usb_class_instance_t;

/* ------------------------------------------------------------------------- */
/* Device state                                                              */
/* ------------------------------------------------------------------------- */

typedef enum {
    USB_DEVICE_STATE_DETACHED = 0,
    USB_DEVICE_STATE_DEFAULT,           /* after bus reset */
    USB_DEVICE_STATE_ADDRESSED,
    USB_DEVICE_STATE_CONFIGURED,
} usb_device_state_t;

typedef enum {
    USB_REBOOT_NONE = 0,
    USB_REBOOT_APPLICATION,
    USB_REBOOT_BOOTSEL,
} usb_reboot_request_t;

typedef struct {
    usb_device_config_t config;
    usb_device_callbacks_t callbacks;
    usb_device_state_t state;
    bool suspended;
    bool remote_wakeup_enabled;         /* set by the host with SET_FEATURE */
    bool sof_callback_enabled;
    uint8_t address;
    uint8_t pending_address;            /* applied after the SET_ADDRESS status stage */
    uint8_t irq_core;                   /* core that services the USB interrupt */
    volatile bool disconnect_requested; /* usb_device_disconnect() from the other core */
    bool initialised;                   /* usb_device_init() has run: the interrupt is live */
    volatile bool wakeup_requested;     /* usb_device_remote_wakeup(): done by the interrupt */
    volatile bool sof_update_requested; /* usb_device_enable_sof_callback(): done by the interrupt */
    volatile uint16_t frame_number;     /* from the last SOF interrupt */
    uint32_t suspended_at_us;           /* usb_time_us() when the bus suspended */
    usb_reboot_request_t pending_reboot; /* carried out after the next status stage */

    usb_class_instance_t classes[PICO_USB_MAX_CLASS_INSTANCES];
    uint8_t class_count;
    bool class_refused;                 /* usb_class_register() had no room: usb_device_init() stops */
    uint8_t current_class;              /* class whose configured() is running, 0xFF = none */
    uint8_t interface_owner[PICO_USB_MAX_INTERFACES];   /* class index per interface, 0xFF = none */
    uint8_t interface_count;

    usb_endpoint_t endpoints_in[USB_HW_ENDPOINT_COUNT];
    usb_endpoint_t endpoints_out[USB_HW_ENDPOINT_COUNT];
    uint8_t next_endpoint_number;       /* allocator for build_descriptors() */
    uint16_t dpram_next_offset;         /* allocator for endpoint buffers */
    uint8_t bulk_in_open_count;         /* E15: SOF interrupt needed while > 0 */

    usb_device_stats_t stats;
} usb_device_t;

extern usb_device_t usb_device;

/* ------------------------------------------------------------------------- */
/* usb_hw.c - register level                                                 */
/* ------------------------------------------------------------------------- */

void usb_hw_init(void);
bool usb_hw_clocks_avoid_e12(uint32_t sys_hz, uint32_t usb_hz);
void usb_hw_connect(void);
void usb_hw_disconnect(void);
void usb_hw_set_address(uint8_t address);
void usb_hw_signal_resume(void);
void usb_hw_enable_sof_interrupt(bool enable);
void usb_hw_force_interrupt(void);
void usb_hw_apply_enumeration_fix(void);

/* ------------------------------------------------------------------------- */
/* usb_endpoint.c                                                            */
/* ------------------------------------------------------------------------- */

void usb_endpoint_reset_all(void);
void usb_endpoint_close_all(void);
usb_endpoint_t *usb_endpoint_lookup(uint8_t address);
void usb_endpoint_handle_buffer_done(uint8_t endpoint_number, bool in);
void usb_endpoint_run_requests(void);
void usb_endpoint_handle_sof(void);
void usb_endpoint_handle_clear_halt(usb_endpoint_t *ep);

/* ------------------------------------------------------------------------- */
/* usb_control.c                                                             */
/* ------------------------------------------------------------------------- */

void usb_control_reset(void);
void usb_control_handle_setup(void);
void usb_control_handle_buffer_done(bool in);
void usb_control_handle_transaction_complete(void);
void usb_control_stall(void);

/* ------------------------------------------------------------------------- */
/* usb_requests.c - standard requests                                        */
/* ------------------------------------------------------------------------- */

bool usb_requests_handle_standard(const usb_setup_packet_t *setup);
bool usb_requests_dispatch_to_class(const usb_setup_packet_t *setup);

/* ------------------------------------------------------------------------- */
/* usb_descriptors.c                                                         */
/* ------------------------------------------------------------------------- */

bool usb_descriptors_build(void);
bool usb_descriptors_strings_fitted(void);
const uint8_t *usb_descriptors_get_device(uint16_t *len);
const uint8_t *usb_descriptors_get_configuration(uint16_t *len);
const uint8_t *usb_descriptors_get_string(uint8_t index, uint16_t *len);

/* ------------------------------------------------------------------------- */
/* usb_ms_os.c - Microsoft OS descriptors                                    */
/* ------------------------------------------------------------------------- */

void usb_ms_os_build(void);
const uint8_t *usb_ms_os_get_string(uint16_t *len);
bool usb_ms_os_handle_vendor_request(const usb_setup_packet_t *setup);

/* ------------------------------------------------------------------------- */
/* usb_device.c                                                              */
/* ------------------------------------------------------------------------- */

void usb_device_handle_bus_reset(void);
bool usb_device_set_configuration(uint8_t value);
void usb_device_set_address_now(void);
void usb_device_irq_handler(void);

/* ------------------------------------------------------------------------- */
/* usb_reboot.c                                                              */
/* ------------------------------------------------------------------------- */

/* A status stage armed with LAST_BUFF has completed (TRANS_COMPLETE) */
void usb_reboot_status_stage_done(void);

/* The host reset the bus before a pending reboot's status stage completed */
void usb_reboot_bus_reset(void);

#endif /* PICO_USB_INTERNAL_H */
