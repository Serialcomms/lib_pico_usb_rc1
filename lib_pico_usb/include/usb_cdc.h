/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_cdc.h
 *  \defgroup pico_usb_cdc pico_usb_cdc
 *  \ingroup pico_usb
 *
 * \brief CDC/ACM class driver: a virtual serial port
 *
 * A COM port on Windows, /dev/ttyACMn on Linux, /dev/cu.usbmodem* on macOS.
 *
 * Each usb_cdc_t is one port. Register it with usb_cdc_init() before
 * usb_device_init(). Data moves through two ring buffers: usb_cdc_write()
 * queues bytes for the host and never blocks, the USB interrupt drains the
 * queue into the double-buffered bulk IN endpoint; received packets are
 * copied into the receive ring by the interrupt and read with usb_cdc_read().
 * When the receive ring is full the host is NAKed (flow control) rather
 * than data being dropped.
 *
 * Callbacks run in the USB interrupt and must not block.
 */

#ifndef PICO_USB_CDC_H
#define PICO_USB_CDC_H

#include <stdint.h>
#include <stdbool.h>

#include "usb_config.h"
#include "usb_std.h"
#include "usb_endpoint.h"
#include "usb_ring_buffer.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief One CDC/ACM port
 *  \ingroup pico_usb_cdc
 *
 * Private: do not access the members directly.
 */
typedef struct usb_cdc usb_cdc_t;

/*! \brief Callbacks for one port, set with usb_cdc_set_callbacks()
 *  \ingroup pico_usb_cdc
 *
 * Each runs in the USB interrupt and must not block. Any may be NULL.
 */
typedef struct {
    void (*rx_available)(usb_cdc_t *cdc);                                   /*!< Bytes arrived */
    void (*tx_space_available)(usb_cdc_t *cdc);                             /*!< Room freed in the transmit ring */
    void (*line_state_changed)(usb_cdc_t *cdc, bool dtr, bool rts);         /*!< Host opened / closed the port */
    /*! The host set the line coding (baud rate, stop bits, parity, data bits) */
    void (*line_coding_changed)(usb_cdc_t *cdc, const usb_cdc_line_coding_t *coding);
    void (*break_received)(usb_cdc_t *cdc, uint16_t duration_ms);          /*!< 0xFFFF = until cleared, 0 = cleared */
} usb_cdc_callbacks_t;

/*! \brief What usb_cdc_init() is given
 *  \ingroup pico_usb_cdc
 */
typedef struct {
    const char *name;               /*!< Interface string shown by some hosts; may be NULL */

    /*! Ring buffer storage. Leave NULL to use the buffers inside usb_cdc_t,
     * sized by PICO_USB_CDC_TX/RX_BUFFER_SIZE. Sizes should be powers of
     * two; others are rounded down. A receive buffer smaller than one
     * 64-byte packet could never take one, so it is replaced by the
     * built-in buffer. */
    uint8_t *tx_storage;
    uint32_t tx_size;               /*!< See tx_storage */
    uint8_t *rx_storage;            /*!< See tx_storage */
    uint32_t rx_size;               /*!< See tx_storage */

    /*! Reboot into BOOTSEL when the host closes the port after setting
     * 1200 baud (see PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD) */
    bool reset_to_bootsel_on_1200_baud;

    /*! false (the default): while the host has the port open (DTR raised)
     * the port reports DCD and DSR on, so terminal programs show it
     * online, and drops them when the port closes.
     * true: leave the modem lines to the application, which sends them
     * with usb_cdc_set_serial_state(). */
    bool manual_serial_state;
} usb_cdc_config_t;

/* Private: do not access the members directly */
/* A bulk endpoint has two hardware buffers */
#define USB_CDC_TX_PACKETS_IN_FLIGHT    2

struct usb_cdc {
    usb_cdc_config_t config;
    usb_cdc_callbacks_t callbacks;
    void (*stdio_rx_available)(usb_cdc_t *cdc);    /* usb_cdc_stdio_init(): called as well as callbacks */

    usb_ring_buffer_t tx;
    usb_ring_buffer_t rx;
    uint8_t tx_default_storage[PICO_USB_CDC_TX_BUFFER_SIZE];
    uint8_t rx_default_storage[PICO_USB_CDC_RX_BUFFER_SIZE];

    uint8_t comm_interface;
    uint8_t data_interface;
    uint8_t notification_address;
    uint8_t in_address;
    uint8_t out_address;

    /* Set and cleared by the interrupt as the host configures the device.
     * Thread code reads each one once (see usb_cdc.c) */
    usb_endpoint_t *volatile notification_ep;
    usb_endpoint_t *volatile in_ep;
    usb_endpoint_t *volatile out_ep;

    usb_cdc_line_coding_t line_coding;
    uint8_t line_state;             /* USB_CDC_CONTROL_LINE_DTR / RTS */
    uint8_t serial_state;           /* USB_CDC_SERIAL_STATE_* last requested */
    uint8_t serial_state_sent;      /* last value the host was told */
    bool tx_zero_length_needed;     /* last packet sent was full size */
    uint8_t tx_in_flight_count;     /* packets handed to the endpoint and not yet sent */
    uint16_t tx_in_flight[USB_CDC_TX_PACKETS_IN_FLIGHT];    /* their lengths, oldest first */
    volatile bool configured;
    volatile bool suspended;        /* bus suspended: the host reads nothing */
    volatile bool detaching;        /* orderly disconnect: serial state held at 0 */
};

/*! \brief Initialise a port and register it with the device core
 *  \ingroup pico_usb_cdc
 *
 * Call before usb_device_init().
 *
 * \param cdc The port; cleared here
 * \param config Copied; may be NULL for the defaults
 */
void usb_cdc_init(usb_cdc_t *cdc, const usb_cdc_config_t *config);

/*! \brief Set, or with NULL clear, the port's callbacks
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \param callbacks Copied; NULL removes them all
 */
void usb_cdc_set_callbacks(usb_cdc_t *cdc, const usb_cdc_callbacks_t *callbacks);

/*! \brief Whether the host has the port open
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return true when the device is configured, the bus is not suspended, and the host has asserted DTR, which is
 *         what a terminal program does when it opens the port
 */
bool usb_cdc_connected(const usb_cdc_t *cdc);

/*! \brief The DTR line as last set by the host
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return true while DTR is asserted
 */
bool usb_cdc_get_dtr(const usb_cdc_t *cdc);

/*! \brief The RTS line as last set by the host
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return true while RTS is asserted
 */
bool usb_cdc_get_rts(const usb_cdc_t *cdc);

/*! \brief The line coding as last set by the host
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return Baud rate, stop bits, parity and data bits; never NULL
 */
const usb_cdc_line_coding_t *usb_cdc_get_line_coding(const usb_cdc_t *cdc);

/* Receive side */

/*! \brief Bytes waiting in the receive ring
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return The number of bytes usb_cdc_read() would return now
 */
uint32_t usb_cdc_available(const usb_cdc_t *cdc);

/*! \brief Read received bytes without blocking
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \param buf Where to put them
 * \param len Most bytes to read
 * \return The number of bytes read; 0 when nothing is waiting
 */
uint32_t usb_cdc_read(usb_cdc_t *cdc, uint8_t *buf, uint32_t len);

/*! \brief Read one received character
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return The character, or -1 when nothing is waiting
 */
int usb_cdc_read_char(usb_cdc_t *cdc);

/*! \brief The character usb_cdc_read_char() would return, left where it is
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return The character, or -1 when nothing is waiting
 */
int usb_cdc_peek_char(const usb_cdc_t *cdc);

/*! \brief Discard received data
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 */
void usb_cdc_read_flush(usb_cdc_t *cdc);

/* Transmit side: non-blocking, returns the number of bytes queued. Nothing
 * is queued while the device is not configured. */

/*! \brief Room in the transmit ring
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \return The number of bytes usb_cdc_write() would queue now; 0 while the device is not configured
 */
uint32_t usb_cdc_write_available(const usb_cdc_t *cdc);

/*! \brief Queue bytes for the host without blocking
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \param buf The bytes
 * \param len How many
 * \return The number of bytes queued: fewer than len when the ring fills, 0 while the device is not configured
 */
uint32_t usb_cdc_write(usb_cdc_t *cdc, const uint8_t *buf, uint32_t len);

/*! \brief Queue one character for the host without blocking
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \param c The character
 * \return false if it was not queued: the ring is full or the device is not configured
 */
bool usb_cdc_write_char(usb_cdc_t *cdc, uint8_t c);

/*! \brief Queue a string for the host without blocking
 *  \ingroup pico_usb_cdc
 *
 * \param cdc The port
 * \param s NUL-terminated; the terminator is not sent
 * \return The number of bytes queued: fewer than the string's length when the ring fills, 0 while the device is
 *         not configured
 */
uint32_t usb_cdc_write_string(usb_cdc_t *cdc, const char *s);

/*! \brief Wait for the transmit ring and endpoint to empty
 *  \ingroup pico_usb_cdc
 *
 * Do not call from an interrupt.
 *
 * \param cdc The port
 * \param timeout_ms Longest to wait, in milliseconds
 * \return false on timeout, or if the host does not have the port open or closes it meanwhile
 */
bool usb_cdc_write_flush(usb_cdc_t *cdc, uint32_t timeout_ms);

/*! \brief Report modem signals to the host
 *  \ingroup pico_usb_cdc
 *
 * The host sees them as carrier detect, ring indicator, and so on.
 * usb_device_orderly_disconnect() and usb_device_reboot() send 0 first,
 * and hold it there until the disconnect.
 *
 * \param cdc The port
 * \param state USB_CDC_SERIAL_STATE_DCD and friends, ORed together
 */
void usb_cdc_set_serial_state(usb_cdc_t *cdc, uint8_t state);

/*! \brief Bind this port to the Pico SDK stdio (printf, getchar, ...)
 *  \ingroup pico_usb_cdc
 *
 * pico_enable_stdio_usb() must be OFF in the project's CMakeLists.txt, as
 * that pulls in TinyUSB.
 *
 * \param cdc The port
 * \return false if another port is already bound, or cdc is NULL
 */
bool usb_cdc_stdio_init(usb_cdc_t *cdc);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_CDC_H */
