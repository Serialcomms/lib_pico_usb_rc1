/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_device.h
 *  \defgroup pico_usb pico_usb
 *
 * \brief USB device core - application interface
 *
 * Typical use:
 *
 * \code
 *   static usb_cdc_t serial;
 *
 *   usb_cdc_init(&serial, NULL);           // register class instances first
 *   usb_device_init(&device_config);       // then bring up the device
 * \endcode
 *
 * Everything after usb_device_init() is interrupt driven; there is no
 * function that has to be polled from the main loop.
 */

#ifndef PICO_USB_DEVICE_H
#define PICO_USB_DEVICE_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_config.h"
#include "usb_std.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief What the device tells the host about itself, for usb_device_init()
 *  \ingroup pico_usb
 */
typedef struct {
    uint16_t vendor_id;
    uint16_t product_id;
    uint16_t device_version;        /*!< bcdDevice, e.g. 0x0100 for 1.00 */
    const char *manufacturer;       /*!< May be NULL */
    const char *product;            /*!< May be NULL */
    const char *serial_number;      /*!< NULL: use the flash unique id */

    /*! \brief A FriendlyName offered to Windows; may be NULL. Read the following before setting
     *
     * Offered through the Microsoft OS extended properties descriptor.
     * NULL leaves that descriptor out altogether, which is the default,
     * what every host other than Windows wants, and what all the examples
     * do.
     *
     * THIS DOES NOT RENAME THE DEVICE, and no value here will. It was
     * added to try, and the attempt is worth recording so that nobody
     * repeats it: Windows asks for the descriptor and writes the value,
     * but into the Device Parameters *subkey* of the device's hardware
     * key, which is where drivers read their own settings and not where
     * Plug and Play looks for a display name. That name comes from
     * FriendlyName at the instance key root, one level up, where the
     * in-box driver's own install has already written its device
     * description. Both values end up present, and the one we cannot
     * reach is the one that shows. Renaming the device needs an INF with
     * an AddReg in its DDInstall.HW section, which is a different and much
     * larger undertaking - docs/HOST_WINDOWS.md section 6 has the measurement,
     * the registry dump behind it, and why there is no INF here.
     *
     * What the mechanism IS good for is properties a driver reads, which
     * is what Device Parameters is for: DeviceInterfaceGUIDs for a
     * WinUSB-accessible function is the usual one. Writing that would mean
     * generalising this field to a name and value rather than hard-coding
     * FriendlyName. Until something needs it, this stays as the evidence
     * that the display-name route is closed.
     */
    const char *ms_friendly_name;

    uint16_t max_power_ma;          /*!< Bus current drawn, 0 to 500 */
    bool self_powered;
    bool remote_wakeup;             /*!< Advertise remote wakeup support */

    /*! \brief Leave the device off the bus until usb_device_connect()
     *
     * false (the default): usb_device_init() connects to the bus at once.
     * true: it sets everything up but leaves the pull-up off, so the host
     * sees nothing until the application calls usb_device_connect() - for
     * example once a flash file system has mounted. A device that only
     * appears when it is ready to answer needs no timing assumptions about
     * how long its own startup takes.
     */
    bool defer_connect;
} usb_device_config_t;

/*! \brief Application callbacks, for usb_device_set_callbacks()
 *  \ingroup pico_usb
 *
 * All callbacks run in interrupt context and must not block. Any may be NULL.
 */
typedef struct {
    void (*configured)(bool configured);    /*!< SET_CONFIGURATION / bus reset */
    void (*suspended)(bool suspended);      /*!< Bus suspend / resume */
    void (*bus_reset)(void);
    void (*sof)(uint16_t frame_number);     /*!< Only while SOF interrupts are on */
} usb_device_callbacks_t;

/*! \brief Counters kept by the device core, read with usb_device_get_stats()
 *  \ingroup pico_usb
 */
typedef struct {
    uint32_t bus_resets;
    uint32_t setup_packets;
    uint32_t stalls;                /*!< Control requests we refused */
    uint32_t suspends;
    uint32_t resumes;
    uint32_t crc_errors;
    uint32_t bit_stuff_errors;
    uint32_t rx_timeouts;
    uint32_t rx_overflows;
    uint32_t data_sequence_errors;
    uint32_t e15_deferrals;         /*!< Bulk IN buffers delayed by the E15 fix */
    uint32_t in_buffer_busy;        /*!< IN buffer refilled while the controller still had it:
                                     * should stay 0; non-zero means corrupted packets */
    uint32_t out_buffer_resyncs;    /*!< Double-buffered OUT completed out of the expected
                                     * order and was put back in step: should stay 0 */
    uint32_t buffer_rearms;         /*!< Buffer armed again because the controller neither held
                                     * nor had transferred it: should stay 0 */
    uint32_t control_reads_ended_early; /*!< Host sent the status before taking all the data */
    uint32_t remote_wakeups;        /*!< Resumes this device signalled */
} usb_device_stats_t;

/*! \brief Build the descriptors, initialise the controller and connect to the bus
 *  \ingroup pico_usb
 *
 * The descriptors are built from the registered class instances. Call
 * once, after the class instances have been initialised. Panics if the
 * class instances, the configuration descriptor or the strings exceed
 * their limits in usb_config.h.
 *
 * All USB interrupts run on the core that calls this. To put them on
 * core 1, call it from core 1 (for example first thing in the function
 * passed to multicore_launch_core1()), or use usb_device_init_on_core1()
 * from usb_multicore.h. Everything else in the public API may be
 * called from either core.
 *
 * \param config The device's identity and options. The structure is copied; the strings it points to are
 *               not, and must stay valid
 */
void usb_device_init(const usb_device_config_t *config);

/*! \brief Set the application's callbacks
 *  \ingroup pico_usb
 *
 * \param callbacks The callbacks; the structure is copied. NULL removes them all
 */
void usb_device_set_callbacks(const usb_device_callbacks_t *callbacks);

/*! \brief Connect to the bus: turn the pull-up on
 *  \ingroup pico_usb
 *
 * usb_device_init() connects automatically unless the config sets
 * defer_connect. Works from either core, after usb_device_init().
 */
void usb_device_connect(void);

/*! \brief Disconnect from the bus: turn the pull-up off
 *  \ingroup pico_usb
 *
 * Works from either core, after usb_device_init().
 */
void usb_device_disconnect(void);

/*! \brief Tell the host each function is going, then disconnect
 *  \ingroup pico_usb
 *
 * Every class with detach hooks (usb_class.h) sends its goodbye - CDC
 * ports drop DCD and DSR, NCM reports the link down - and the device
 * waits, up to PICO_USB_DETACH_TIMEOUT_MS, for the host to collect them
 * before dropping the pull-up. The host's terminal or network manager then
 * sees a carrier loss rather than a device vanishing mid-session.
 *
 * Falls back to a plain usb_device_disconnect() when there is nobody to
 * tell (not configured, suspended) or no way to wait for the answer:
 * called from an interrupt handler. Not to be called with interrupts
 * disabled on the core that services the USB interrupt. Works from either
 * core.
 */
void usb_device_orderly_disconnect(void);

/*! \brief Disconnect in an orderly way, then reboot. Does not return
 *  \ingroup pico_usb
 *
 * Orderly disconnect, wait PICO_USB_REBOOT_DISCONNECT_MS so the hub and
 * host see the device leave, then reboot. Works from either core.
 *
 * The other core keeps running during the wait and is reset with this one,
 * so stop any flash writes it may be doing first. Inside a control_request()
 * callback use usb_device_reboot_after_status() (usb_class.h) instead, so
 * the host's request completes before the device goes.
 *
 * \param to_bootsel true to reboot into BOOTSEL, false into the application
 */
void usb_device_reboot(bool to_bootsel);

/*! \brief Whether the host has configured the device
 *  \ingroup pico_usb
 *
 * \return true while the device is in the configured state
 */
bool usb_device_is_configured(void);

/*! \brief Whether the bus is suspended
 *  \ingroup pico_usb
 *
 * \return true while the device is suspended
 */
bool usb_device_is_suspended(void);

/*! \brief The device's bus address
 *  \ingroup pico_usb
 *
 * \return The address the host assigned, or 0 while it has none
 */
uint8_t usb_device_get_address(void);

/*! \brief The frame number of the last SOF
 *  \ingroup pico_usb
 *
 * \return The frame number (11 bits)
 */
uint16_t usb_device_get_frame_number(void);

/*! \brief Whether the host has enabled remote wakeup
 *  \ingroup pico_usb
 *
 * \return true once the host has enabled remote wakeup with SET_FEATURE
 */
bool usb_device_remote_wakeup_enabled(void);

/*! \brief Signal resume to a suspended host
 *  \ingroup pico_usb
 *
 * On true the suspend is over: the classes and the suspended callback are
 * told so from the USB interrupt, without waiting for the host's resume to
 * be seen. Safe from either core.
 *
 * \return false if the device is not suspended, the host has not enabled remote wakeup, or the bus has been
 *         suspended for less than the 5 ms USB 2.0 section 7.1.7.7 requires before a device may signal
 *         (try again shortly)
 */
bool usb_device_remote_wakeup(void);

/*! \brief Enable or disable the start-of-frame callback (1 kHz)
 *  \ingroup pico_usb
 *
 * Safe from either core, before or after usb_device_init(): the USB
 * interrupt applies it.
 *
 * \param enable true to have the sof callback called on every frame
 */
void usb_device_enable_sof_callback(bool enable);

/*! \brief The core that services the USB interrupt
 *  \ingroup pico_usb
 *
 * \return 0 or 1
 */
uint8_t usb_device_get_irq_core(void);

/*! \brief The device core's counters
 *  \ingroup pico_usb
 *
 * \return The live counters, zeroed by usb_device_init()
 */
const usb_device_stats_t *usb_device_get_stats(void);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_DEVICE_H */
