/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_config.h
 *  \defgroup pico_usb_config pico_usb_config
 *  \ingroup pico_usb
 *
 * \brief Compile-time configuration
 *
 * Every value can be overridden from CMake:
 *
 * \code
 *   target_compile_definitions(my_app PRIVATE PICO_USB_CDC_TX_BUFFER_SIZE=2048)
 * \endcode
 */

#ifndef PICO_USB_CONFIG_H
#define PICO_USB_CONFIG_H

#if !defined(PICO_USB_HOST_TEST)
#include "pico.h"
#endif

/* ------------------------------------------------------------------------- */
/* Core                                                                      */
/* ------------------------------------------------------------------------- */

/* Class driver instances registered with the core */
#ifndef PICO_USB_MAX_CLASS_INSTANCES
#define PICO_USB_MAX_CLASS_INSTANCES        4
#endif

/* Interfaces across all classes */
#ifndef PICO_USB_MAX_INTERFACES
#define PICO_USB_MAX_INTERFACES             8
#endif

/* String descriptors, including the three device strings. NCM adds two
 * (its name and the MAC address). */
#ifndef PICO_USB_MAX_STRINGS
#define PICO_USB_MAX_STRINGS                12
#endif

/* Assembled configuration descriptor. CDC + HID + NCM is a little over
 * 200 bytes. */
#ifndef PICO_USB_CONFIG_DESCRIPTOR_MAX
#define PICO_USB_CONFIG_DESCRIPTOR_MAX      384
#endif

/* EP0 data stage buffer, IN and OUT */
#ifndef PICO_USB_CONTROL_BUFFER_SIZE
#define PICO_USB_CONTROL_BUFFER_SIZE        256
#endif

/* Generated string descriptors, in characters */
#ifndef PICO_USB_MAX_STRING_CHARS
#define PICO_USB_MAX_STRING_CHARS           64
#endif

/* bcdUSB. 2.10 would need a BOS descriptor, which the core does not supply. */
#ifndef PICO_USB_BCD_USB
#define PICO_USB_BCD_USB                    0x0200
#endif

/* Microsoft OS descriptors 1.0, so Windows can match a driver from a class
 * driver's compatible ID. Costs nothing if no class declares one. */
#ifndef PICO_USB_MS_OS_DESCRIPTORS
#define PICO_USB_MS_OS_DESCRIPTORS          1
#endif

/* Vendor request code for them. Any non-zero value no class driver uses. */
#ifndef PICO_USB_MS_OS_VENDOR_CODE
#define PICO_USB_MS_OS_VENDOR_CODE          0x5E
#endif

/* Longest usb_device_config_t.ms_friendly_name, in characters; longer is
 * truncated. Its buffer (two bytes per character) exists only when the name
 * is set. */
#ifndef PICO_USB_MS_OS_FRIENDLY_NAME_MAX
#define PICO_USB_MS_OS_FRIENDLY_NAME_MAX    63
#endif

/* How long usb_device_reboot() stays disconnected before rebooting. A bare
 * chip reset drops the pull-up for a few milliseconds, which a hub polled up
 * to 256 ms apart can miss, leaving the host holding the old device. */
#ifndef PICO_USB_REBOOT_DISCONNECT_MS
#define PICO_USB_REBOOT_DISCONNECT_MS       600
#endif

/* Longest usb_device_orderly_disconnect() waits, before dropping the
 * pull-up, for the host to collect each class's goodbye (CDC: DCD and DSR
 * off; NCM: link down). Bounds the wait when the host has stopped polling. */
#ifndef PICO_USB_DETACH_TIMEOUT_MS
#define PICO_USB_DETACH_TIMEOUT_MS          1000
#endif

/* USB interrupt priority (0 highest, 0xC0 lowest) */
#ifndef PICO_USB_IRQ_PRIORITY
#define PICO_USB_IRQ_PRIORITY               PICO_DEFAULT_IRQ_PRIORITY
#endif

#ifndef PICO_USB_DOUBLE_BUFFER_BULK
#define PICO_USB_DOUBLE_BUFFER_BULK         1
#endif

/* One packet per polling interval, so a second buffer gains nothing */
#ifndef PICO_USB_DOUBLE_BUFFER_INTERRUPT
#define PICO_USB_DOUBLE_BUFFER_INTERRUPT    0
#endif

/* Count SIE errors (CRC, bit stuff, timeout, overflow, data sequence) */
#ifndef PICO_USB_COUNT_ERRORS
#define PICO_USB_COUNT_ERRORS               1
#endif

/* ------------------------------------------------------------------------- */
/* Errata                                                                    */
/* ------------------------------------------------------------------------- */

/* RP2040-E15: arm no bulk IN buffer in the last 200 us of a frame, for
 * Raspberry Pi 4 / 400 hubs. Costs one SOF interrupt per millisecond while
 * bulk IN endpoints are open; no measurable throughput (Tiny 2040, 125 MHz:
 * 6832 kbit/s device to host either way). */
#ifndef PICO_USB_RP2040_E15_FIX
#if defined(PICO_RP2040) && PICO_RP2040
#define PICO_USB_RP2040_E15_FIX             1
#else
#define PICO_USB_RP2040_E15_FIX             0
#endif
#endif

/* RP2040-E5: B0/B1 silicon fails to leave reset on a busy bus. Uses the SDK's
 * pico_fix_rp2040_usb_device_enumeration when built with B0/B1 support. */
#ifndef PICO_USB_RP2040_E5_FIX
#if defined(PICO_RP2040) && PICO_RP2040
#define PICO_USB_RP2040_E5_FIX              1
#else
#define PICO_USB_RP2040_E5_FIX              0
#endif
#endif

/* ------------------------------------------------------------------------- */
/* CDC                                                                       */
/* ------------------------------------------------------------------------- */

#ifndef PICO_USB_CDC_TX_BUFFER_SIZE
#define PICO_USB_CDC_TX_BUFFER_SIZE         1024
#endif

#ifndef PICO_USB_CDC_RX_BUFFER_SIZE
#define PICO_USB_CDC_RX_BUFFER_SIZE         1024
#endif

/* usb_cdc_config_t.manual_serial_state when no config is given. 0: DCD and
 * DSR follow DTR. 1: the application sends them. */
#ifndef PICO_USB_CDC_MANUAL_SERIAL_STATE
#define PICO_USB_CDC_MANUAL_SERIAL_STATE             0
#endif

/* Reboot to BOOTSEL when the port is opened at 1200 baud and DTR dropped, so
 * "picotool load -f" needs no button */
#ifndef PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD
#define PICO_USB_CDC_RESET_TO_BOOTSEL_ON_1200_BAUD   0
#endif

/* How long printf waits for buffer space, while the port is open, before
 * dropping output */
#ifndef PICO_USB_CDC_STDIO_WRITE_TIMEOUT_MS
#define PICO_USB_CDC_STDIO_WRITE_TIMEOUT_MS 500
#endif

/* ------------------------------------------------------------------------- */
/* NCM                                                                       */
/* ------------------------------------------------------------------------- */

/* Transmit (IN) and receive (OUT) NTB sizes. At least USB_NCM_NTB_MIN_SIZE and
 * one PICO_USB_NCM_MTU frame plus headers. The OUT size is reported to the
 * host in GET_NTB_PARAMETERS.
 *
 * 2048 is the RAM-minimal default and holds exactly one MTU frame (1,542
 * bytes with headers), so nothing is aggregated. Measured on a Tiny 2350
 * with an Ubuntu host:
 *
 *   PICO_USB_NCM_NTB_IN_SIZE   2048 -> 8192  +3.4% transmit
 *   PICO_USB_NCM_NTB_OUT_SIZE  2048 -> 4096  +3.5% receive
 *
 * Receive gains nothing above 4096: Linux puts two datagrams in a block and
 * no more. For throughput use IN 8192 / OUT 4096 with
 * PICO_USB_NCM_TX_QUEUE_SIZE 8192, as examples/ncm_iperf does. */
#ifndef PICO_USB_NCM_NTB_IN_SIZE
#define PICO_USB_NCM_NTB_IN_SIZE            2048
#endif

#ifndef PICO_USB_NCM_NTB_OUT_SIZE
#define PICO_USB_NCM_NTB_OUT_SIZE           2048
#endif

/* Datagrams per transmitted and per received NTB; four bytes of pointer
 * table each */
#ifndef PICO_USB_NCM_MAX_DATAGRAMS_IN
#define PICO_USB_NCM_MAX_DATAGRAMS_IN       8
#endif

#ifndef PICO_USB_NCM_MAX_DATAGRAMS_OUT
#define PICO_USB_NCM_MAX_DATAGRAMS_OUT      8
#endif

/* Largest Ethernet frame: 14-byte header plus 1500 payload. No FCS over USB. */
#ifndef PICO_USB_NCM_MTU
#define PICO_USB_NCM_MTU                    1514
#endif

/* Frames waiting for the interrupt to pack them into an NTB, two-byte length
 * each. A power of two, holding at least one MTU frame.
 *
 * Only queued frames can be aggregated, so match this to
 * PICO_USB_NCM_NTB_IN_SIZE. At 2048 it holds one MTU frame; leaving it there
 * with an 8192 block cost 5.7% of transmit throughput, and 16384 measured no
 * better than 8192. */
#ifndef PICO_USB_NCM_TX_QUEUE_SIZE
#define PICO_USB_NCM_TX_QUEUE_SIZE          2048
#endif

/* Link speed in CONNECTION_SPEED_CHANGE, bits per second. Hosts only display
 * it. */
#ifndef PICO_USB_NCM_LINK_SPEED_BPS
#define PICO_USB_NCM_LINK_SPEED_BPS         12000000
#endif

/* Report link up as soon as the host configures the device, rather than on
 * usb_ncm_set_link_up() */
#ifndef PICO_USB_NCM_LINK_UP_ON_CONFIGURE
#define PICO_USB_NCM_LINK_UP_ON_CONFIGURE   1
#endif

/* Orderly disconnect: how long, from its start, the host is left to bring
 * the interface down after collecting the link-down notification (its
 * network manager deconfigures addresses and routes) before the device
 * goes. Ends early if the host deselects the data interface. Capped by
 * PICO_USB_DETACH_TIMEOUT_MS. */
#ifndef PICO_USB_NCM_DETACH_LINK_MS
#define PICO_USB_NCM_DETACH_LINK_MS         500
#endif

/* Apply SET_ETHERNET_PACKET_FILTER (ECM 1.2 6.2.4) to frames going to the
 * host; 0 only records it. Nothing is filtered until the host sends it.
 * Dropped frames are counted by usb_ncm_frames_filtered(). Source addresses
 * are never checked: a bridged guest such as DECnet Phase IV chooses its
 * own. */
#ifndef PICO_USB_NCM_HOST_PACKET_FILTER
#define PICO_USB_NCM_HOST_PACKET_FILTER     1
#endif

/* ------------------------------------------------------------------------- */
/* Network console (pico_usb_ncm_telnet)                                     */
/* ------------------------------------------------------------------------- */

#ifndef PICO_USB_NCM_TELNET_PORT
#define PICO_USB_NCM_TELNET_PORT            23
#endif

/* Output buffer, a power of two. With no client it keeps the latest output
 * for replay on connect; a connected client too slow to drain it loses
 * output, counted. */
#ifndef PICO_USB_NCM_TELNET_TX_BUFFER_SIZE
#define PICO_USB_NCM_TELNET_TX_BUFFER_SIZE  4096
#endif

/* Input buffer, a power of two. When full, TCP holds the rest at the client. */
#ifndef PICO_USB_NCM_TELNET_RX_BUFFER_SIZE
#define PICO_USB_NCM_TELNET_RX_BUFFER_SIZE  256
#endif

/* ------------------------------------------------------------------------- */
/* SSH console server (pico_usb_ncm_sshd)                                    */
/* ------------------------------------------------------------------------- */

#ifndef PICO_USB_NCM_SSHD_PORT
#define PICO_USB_NCM_SSHD_PORT              22
#endif

/* Output buffer, a power of two. Before a session opens it keeps the latest
 * output, replayed after login; an open session too slow to drain it loses
 * output, counted. */
#ifndef PICO_USB_NCM_SSHD_TX_BUFFER_SIZE
#define PICO_USB_NCM_SSHD_TX_BUFFER_SIZE    4096
#endif

/* Input buffer, a power of two; also the channel window offered to the
 * client, so it never overflows */
#ifndef PICO_USB_NCM_SSHD_RX_BUFFER_SIZE
#define PICO_USB_NCM_SSHD_RX_BUFFER_SIZE    256
#endif

/* Largest packet accepted (RFC 4253 packet_length). Bounds the input
 * buffer; must hold the client's KEXINIT, about 1.5-2 KB from OpenSSH. */
#ifndef PICO_USB_NCM_SSHD_MAX_PACKET
#define PICO_USB_NCM_SSHD_MAX_PACKET        4096
#endif

/* Time allowed from connecting to a successful login */
#ifndef PICO_USB_NCM_SSHD_LOGIN_GRACE_MS
#define PICO_USB_NCM_SSHD_LOGIN_GRACE_MS    30000
#endif

/* Failed password attempts allowed per connection, and the delay before
 * each failure is answered */
#ifndef PICO_USB_NCM_SSHD_MAX_AUTH_TRIES
#define PICO_USB_NCM_SSHD_MAX_AUTH_TRIES    3
#endif

#ifndef PICO_USB_NCM_SSHD_AUTH_DELAY_MS
#define PICO_USB_NCM_SSHD_AUTH_DELAY_MS     1000
#endif

/* ------------------------------------------------------------------------- */
/* Mass storage (pico_usb_msc, pico_usb_msc_flash)                           */
/* ------------------------------------------------------------------------- */

/* A write-back medium (the flash disk) is written back once the host has
 * written nothing for this long. Linux never sends SYNCHRONIZE CACHE to a
 * USB disk, so this bounds what pulling the cable can lose. */
#ifndef PICO_USB_MSC_IDLE_FLUSH_MS
#define PICO_USB_MSC_IDLE_FLUSH_MS          200
#endif

/* Coming back by itself after the host powers the drive off. A desktop's
 * "Eject" or "Safely Remove" (udisks power-off) sends START STOP UNIT and
 * then disables the hub port, which takes the whole device - serial port
 * too - off the host until a cable is replugged. When set, a suspend that
 * starts within PICO_USB_MSC_RECONNECT_ARM_MS of a host stop or eject, and
 * lasts PICO_USB_MSC_RECONNECT_MS, is taken for that: the device drops its
 * pull-up for PICO_USB_MSC_RECONNECT_GAP_MS and connects again, with the
 * disk inserted, and the host enumerates it afresh. Off (0) by default: a
 * disk the user ejected should stay ejected. */
#ifndef PICO_USB_MSC_RECONNECT_MS
#define PICO_USB_MSC_RECONNECT_MS           0
#endif

#ifndef PICO_USB_MSC_RECONNECT_ARM_MS
#define PICO_USB_MSC_RECONNECT_ARM_MS       5000
#endif

#ifndef PICO_USB_MSC_RECONNECT_GAP_MS
#define PICO_USB_MSC_RECONNECT_GAP_MS       500
#endif

/* Flash disk size in bytes, a multiple of 4096. It ends just below the
 * SSH host key sector (pico_usb_ncm_sshd), which is below the Bluetooth
 * bank and, on RP2350 with A2 support, the sector RP2350-E10 overwrites;
 * see usb_msc_flash.h. */
#ifndef PICO_USB_MSC_FLASH_SIZE
#define PICO_USB_MSC_FLASH_SIZE             (512u * 1024u)
#endif

/* usb_msc_flash_medium() gives a write-protected medium; the application
 * can change it later with usb_msc_set_read_only() */
#ifndef PICO_USB_MSC_FLASH_READ_ONLY
#define PICO_USB_MSC_FLASH_READ_ONLY        0
#endif

/* Format the disk FAT12 when it is found blank (every byte 0xFF) */
#ifndef PICO_USB_MSC_FLASH_FORMAT_IF_BLANK
#define PICO_USB_MSC_FLASH_FORMAT_IF_BLANK  1
#endif

/* Volume label given by that format, at most 11 characters: the chip */
#ifndef PICO_USB_MSC_FLASH_LABEL
#if defined(PICO_RP2040) && PICO_RP2040
#define PICO_USB_MSC_FLASH_LABEL            "RP2040-DISK"
#else
#define PICO_USB_MSC_FLASH_LABEL            "RP2350-DISK"
#endif
#endif

/* ------------------------------------------------------------------------- */
/* HID                                                                       */
/* ------------------------------------------------------------------------- */

/* Largest report, including report ID, that SET_REPORT may deliver */
#ifndef PICO_USB_HID_MAX_REPORT_SIZE
#define PICO_USB_HID_MAX_REPORT_SIZE        64
#endif

#endif /* PICO_USB_CONFIG_H */
