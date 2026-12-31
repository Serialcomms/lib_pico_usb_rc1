/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_hid.h
 *  \defgroup pico_usb_hid pico_usb_hid
 *  \ingroup pico_usb
 *
 * \brief HID class driver: joysticks, gamepads, keyboards, mice and any other device described by a HID report
 *        descriptor
 *
 * Each usb_hid_t is one HID interface with an interrupt IN endpoint and,
 * optionally, an interrupt OUT endpoint for output reports (keyboard LEDs,
 * force feedback). The application supplies the report descriptor and
 * sends input reports with usb_hid_send_report(); the host's GET_REPORT,
 * SET_REPORT and protocol requests arrive through callbacks.
 *
 * Callbacks run in the USB interrupt and must not block.
 */

#ifndef PICO_USB_HID_H
#define PICO_USB_HID_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_config.h"
#include "usb_std.h"
#include "usb_endpoint.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief One HID interface
 *  \ingroup pico_usb_hid
 *
 * Private: do not access the members directly.
 */
typedef struct usb_hid usb_hid_t;

/*! \brief Callbacks for one interface, set with usb_hid_set_callbacks()
 *  \ingroup pico_usb_hid
 *
 * Each runs in the USB interrupt and must not block. Any may be NULL.
 * report_type is USB_HID_REPORT_TYPE_INPUT, _OUTPUT or _FEATURE.
 */
typedef struct {
    /*! The host asks for a report with GET_REPORT (and the first time it
     * reads an input report on some systems). Fill buf with the report
     * body, without the report id, and return its length; return 0 to
     * STALL the request. */
    uint16_t (*get_report)(usb_hid_t *hid, uint8_t report_id, uint8_t report_type, uint8_t *buf, uint16_t max_len);

    /*! A report arrived by SET_REPORT (any type) or on the OUT endpoint
     * (output reports). data excludes the report id; report_id is 0 when
     * the descriptor does not use ids. */
    void (*set_report)(usb_hid_t *hid, uint8_t report_id, uint8_t report_type, const uint8_t *data, uint16_t len);

    /*! SET_PROTOCOL from a BIOS or boot loader: USB_HID_PROTOCOL_MODE_BOOT
     * or USB_HID_PROTOCOL_MODE_REPORT. Only sent to boot-protocol devices. */
    void (*protocol_changed)(usb_hid_t *hid, uint8_t protocol);

    /*! The previous input report has been collected by the host and
     * usb_hid_send_report() will succeed again */
    void (*report_sent)(usb_hid_t *hid);
} usb_hid_callbacks_t;

/*! \brief What usb_hid_init() is given
 *  \ingroup pico_usb_hid
 */
typedef struct {
    const uint8_t *report_descriptor;
    uint16_t report_descriptor_length;
    const char *name;               /*!< Interface string; may be NULL */
    uint8_t poll_interval_ms;       /*!< bInterval, 1 to 255; 0 means 10 */
    uint8_t in_packet_size;         /*!< Largest input report incl. id, up to 64; 0 means 64 */
    bool use_report_ids;            /*!< The descriptor contains REPORT_ID items */
    bool boot_keyboard;             /*!< Advertise the boot keyboard protocol */
    bool boot_mouse;                /*!< Advertise the boot mouse protocol */
    bool output_endpoint;           /*!< Add an interrupt OUT endpoint for output reports */
    uint8_t out_packet_size;        /*!< Largest output report incl. id, up to 64; 0 means 64 */
} usb_hid_config_t;

/* Private: do not access the members directly */
struct usb_hid {
    usb_hid_config_t config;
    usb_hid_callbacks_t callbacks;

    uint8_t interface;
    uint8_t in_address;
    uint8_t out_address;
    usb_endpoint_t *volatile in_ep;     /* set / cleared by the interrupt */
    usb_endpoint_t *volatile out_ep;

    uint8_t protocol;               /* USB_HID_PROTOCOL_MODE_* */
    uint8_t idle_rate;              /* SET_IDLE value, in 4 ms units; 0 = report on change only */
    volatile bool configured;

    uint8_t hid_descriptor[9];      /* kept for GET_DESCRIPTOR(HID) */
    uint8_t set_report_id;
    uint8_t set_report_type;
};

/*! \brief Initialise an interface and register it with the device core
 *  \ingroup pico_usb_hid
 *
 * Call before usb_device_init().
 *
 * Panics if PICO_USB_MAX_CLASS_INSTANCES HID interfaces exist already.
 *
 * \param hid The interface; cleared here
 * \param config Copied; must not be NULL. The report descriptor it points to must stay valid
 */
void usb_hid_init(usb_hid_t *hid, const usb_hid_config_t *config);

/*! \brief Set, or with NULL clear, the interface's callbacks
 *  \ingroup pico_usb_hid
 *
 * \param hid The interface
 * \param callbacks Copied; NULL removes them all
 */
void usb_hid_set_callbacks(usb_hid_t *hid, const usb_hid_callbacks_t *callbacks);

/*! \brief Whether usb_hid_send_report() would succeed
 *  \ingroup pico_usb_hid
 *
 * \param hid The interface
 * \return true when the device is configured and the IN endpoint can take a report
 */
bool usb_hid_ready(const usb_hid_t *hid);

/*! \brief Queue one input report
 *  \ingroup pico_usb_hid
 *
 * Safe from either core.
 *
 * \param hid The interface
 * \param report_id Prefixed when the descriptor uses report ids; pass 0 otherwise
 * \param report The report body, without the report id; copied
 * \param len Bytes in report
 * \return false if the device is not configured, the previous report has not been collected yet or the report
 *         is too long for the endpoint
 */
bool usb_hid_send_report(usb_hid_t *hid, uint8_t report_id, const void *report, uint16_t len);

/*! \brief Current protocol
 *  \ingroup pico_usb_hid
 *
 * \param hid The interface
 * \return USB_HID_PROTOCOL_MODE_BOOT or USB_HID_PROTOCOL_MODE_REPORT
 */
uint8_t usb_hid_get_protocol(const usb_hid_t *hid);

/*! \brief Idle rate requested by the host
 *  \ingroup pico_usb_hid
 *
 * \param hid The interface
 * \return The rate in milliseconds; 0 = no periodic repeat
 */
uint16_t usb_hid_get_idle_ms(const usb_hid_t *hid);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_HID_H */
