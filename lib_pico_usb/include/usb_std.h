/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_std.h
 *  \defgroup pico_usb_std pico_usb_std
 *  \ingroup pico_usb
 *
 * \brief USB 2.0 specification constants and structures (Chapter 9)
 *
 * Also the CDC and HID class values used by the bundled class drivers.
 */

#ifndef PICO_USB_STD_H
#define PICO_USB_STD_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Setup packet (USB 2.0 section 9.3)                                        */
/* ------------------------------------------------------------------------- */

typedef struct __attribute__((packed)) {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} usb_setup_packet_t;

/* bmRequestType bit fields */
#define USB_REQUEST_DIRECTION_MASK      0x80
#define USB_REQUEST_DIRECTION_OUT       0x00
#define USB_REQUEST_DIRECTION_IN        0x80

#define USB_REQUEST_TYPE_MASK           0x60
#define USB_REQUEST_TYPE_STANDARD       0x00
#define USB_REQUEST_TYPE_CLASS          0x20
#define USB_REQUEST_TYPE_VENDOR         0x40

#define USB_REQUEST_RECIPIENT_MASK      0x1F
#define USB_REQUEST_RECIPIENT_DEVICE    0x00
#define USB_REQUEST_RECIPIENT_INTERFACE 0x01
#define USB_REQUEST_RECIPIENT_ENDPOINT  0x02
#define USB_REQUEST_RECIPIENT_OTHER     0x03

static inline bool usb_setup_is_in(const usb_setup_packet_t *setup) {
    return (setup->bmRequestType & USB_REQUEST_DIRECTION_MASK) == USB_REQUEST_DIRECTION_IN;
}

static inline uint8_t usb_setup_type(const usb_setup_packet_t *setup) {
    return setup->bmRequestType & USB_REQUEST_TYPE_MASK;
}

static inline uint8_t usb_setup_recipient(const usb_setup_packet_t *setup) {
    return setup->bmRequestType & USB_REQUEST_RECIPIENT_MASK;
}

/* Standard request codes (table 9-4) */
#define USB_REQUEST_GET_STATUS          0x00
#define USB_REQUEST_CLEAR_FEATURE       0x01
#define USB_REQUEST_SET_FEATURE         0x03
#define USB_REQUEST_SET_ADDRESS         0x05
#define USB_REQUEST_GET_DESCRIPTOR      0x06
#define USB_REQUEST_SET_DESCRIPTOR      0x07
#define USB_REQUEST_GET_CONFIGURATION   0x08
#define USB_REQUEST_SET_CONFIGURATION   0x09
#define USB_REQUEST_GET_INTERFACE       0x0A
#define USB_REQUEST_SET_INTERFACE       0x0B
#define USB_REQUEST_SYNCH_FRAME         0x0C

/* Feature selectors (table 9-6) */
#define USB_FEATURE_ENDPOINT_HALT       0x00
#define USB_FEATURE_DEVICE_REMOTE_WAKEUP 0x01
#define USB_FEATURE_TEST_MODE           0x02

/* GET_STATUS device bits */
#define USB_STATUS_DEVICE_SELF_POWERED  0x0001
#define USB_STATUS_DEVICE_REMOTE_WAKEUP 0x0002
#define USB_STATUS_ENDPOINT_HALT        0x0001

/* Descriptor types (table 9-5) */
#define USB_DESCRIPTOR_TYPE_DEVICE                  0x01
#define USB_DESCRIPTOR_TYPE_CONFIGURATION           0x02
#define USB_DESCRIPTOR_TYPE_STRING                  0x03
#define USB_DESCRIPTOR_TYPE_INTERFACE               0x04
#define USB_DESCRIPTOR_TYPE_ENDPOINT                0x05
#define USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER        0x06
#define USB_DESCRIPTOR_TYPE_OTHER_SPEED_CONFIG      0x07
#define USB_DESCRIPTOR_TYPE_INTERFACE_POWER         0x08
#define USB_DESCRIPTOR_TYPE_OTG                     0x09
#define USB_DESCRIPTOR_TYPE_DEBUG                   0x0A
#define USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION   0x0B
#define USB_DESCRIPTOR_TYPE_BOS                     0x0F
#define USB_DESCRIPTOR_TYPE_DEVICE_CAPABILITY       0x10
#define USB_DESCRIPTOR_TYPE_CS_INTERFACE            0x24
#define USB_DESCRIPTOR_TYPE_CS_ENDPOINT             0x25

/* ------------------------------------------------------------------------- */
/* Microsoft OS descriptors, version 1.0                                     */
/* ------------------------------------------------------------------------- */

/* String index the host asks for, and the signature it looks for there */
#define USB_MS_OS_STRING_INDEX                      0xEE
#define USB_MS_OS_STRING_LENGTH                     0x12
#define USB_MS_OS_SIGNATURE                         "MSFT100"
#define USB_MS_OS_SIGNATURE_CHARS                   7

/* wIndex of the vendor request that follows */
#define USB_MS_OS_INDEX_EXTENDED_COMPAT_ID          0x0004
#define USB_MS_OS_INDEX_EXTENDED_PROPERTIES         0x0005

/* Extended compatible ID descriptor: a header then one section per function */
#define USB_MS_OS_BCD_VERSION                       0x0100
#define USB_MS_OS_COMPAT_HEADER_LENGTH              16
#define USB_MS_OS_COMPAT_FUNCTION_LENGTH            24
#define USB_MS_OS_COMPAT_ID_CHARS                   8
#define USB_MS_OS_COMPAT_FUNCTION_RESERVED          0x01

/* The compatible ID that gets Windows to load its in-box NCM driver */
#define USB_MS_OS_COMPAT_ID_NCM                     "WINNCM"

/* Extended properties descriptor: a header then one section per property.
 *
 * The section is variable length, so these are the fixed parts of it:
 * dwSize, dwPropertyDataType, wPropertyNameLength and dwPropertyDataLength
 * come to 14 bytes, with the name and the value between them. Both strings
 * are NUL-terminated UTF-16LE and both lengths count the terminator. */
#define USB_MS_OS_PROPERTIES_HEADER_LENGTH          10
#define USB_MS_OS_PROPERTIES_SECTION_OVERHEAD       14

/* Offsets within a section, up to the end of the property name */
#define USB_MS_OS_PROPERTY_OFFSET_SIZE              0
#define USB_MS_OS_PROPERTY_OFFSET_TYPE              4
#define USB_MS_OS_PROPERTY_OFFSET_NAME_LENGTH       8
#define USB_MS_OS_PROPERTY_OFFSET_NAME              10

/* wPropertyDataType values; only REG_SZ is used here */
#define USB_MS_OS_PROPERTY_TYPE_SZ                  1

/* The property name Windows displays in Device Manager in preference to the
 * driver's own device description */
#define USB_MS_OS_PROPERTY_FRIENDLY_NAME            "FriendlyName"

/* Device / interface class codes */
#define USB_CLASS_PER_INTERFACE         0x00
#define USB_CLASS_AUDIO                 0x01
#define USB_CLASS_CDC                   0x02
#define USB_CLASS_HID                   0x03
#define USB_CLASS_MASS_STORAGE          0x08
#define USB_CLASS_CDC_DATA              0x0A
#define USB_CLASS_MISC                  0xEF
#define USB_CLASS_VENDOR_SPECIFIC       0xFF

/* Mass storage (MSC 1.0 overview, Bulk-Only Transport 1.0) */
#define USB_MSC_SUBCLASS_SCSI           0x06    /* SCSI transparent command set */
#define USB_MSC_PROTOCOL_BOT            0x50    /* Bulk-Only Transport */
#define USB_MSC_REQUEST_RESET           0xFF    /* Bulk-Only Mass Storage Reset */
#define USB_MSC_REQUEST_GET_MAX_LUN     0xFE

/* Misc class, used with interface association descriptors */
#define USB_MISC_SUBCLASS_COMMON        0x02
#define USB_MISC_PROTOCOL_IAD           0x01

/* Endpoint attributes */
#define USB_TRANSFER_TYPE_CONTROL       0x00
#define USB_TRANSFER_TYPE_ISOCHRONOUS   0x01
#define USB_TRANSFER_TYPE_BULK          0x02
#define USB_TRANSFER_TYPE_INTERRUPT     0x03

#define USB_ENDPOINT_DIRECTION_MASK     0x80
#define USB_ENDPOINT_DIRECTION_IN       0x80
#define USB_ENDPOINT_DIRECTION_OUT      0x00
#define USB_ENDPOINT_NUMBER_MASK        0x0F

static inline bool usb_endpoint_is_in(uint8_t address) {
    return (address & USB_ENDPOINT_DIRECTION_MASK) != 0;
}

static inline uint8_t usb_endpoint_number(uint8_t address) {
    return address & USB_ENDPOINT_NUMBER_MASK;
}

/* Configuration descriptor bmAttributes */
#define USB_CONFIG_ATTRIBUTE_RESERVED_SET   0x80
#define USB_CONFIG_ATTRIBUTE_SELF_POWERED   0x40
#define USB_CONFIG_ATTRIBUTE_REMOTE_WAKEUP  0x20

#define USB_LANGID_ENGLISH_US           0x0409

/* ------------------------------------------------------------------------- */
/* Standard descriptors                                                      */
/* ------------------------------------------------------------------------- */

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
} usb_device_descriptor_t;

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t wTotalLength;
    uint8_t  bNumInterfaces;
    uint8_t  bConfigurationValue;
    uint8_t  iConfiguration;
    uint8_t  bmAttributes;
    uint8_t  bMaxPower;
} usb_configuration_descriptor_t;

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bFirstInterface;
    uint8_t  bInterfaceCount;
    uint8_t  bFunctionClass;
    uint8_t  bFunctionSubClass;
    uint8_t  bFunctionProtocol;
    uint8_t  iFunction;
} usb_interface_association_descriptor_t;

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bInterfaceNumber;
    uint8_t  bAlternateSetting;
    uint8_t  bNumEndpoints;
    uint8_t  bInterfaceClass;
    uint8_t  bInterfaceSubClass;
    uint8_t  bInterfaceProtocol;
    uint8_t  iInterface;
} usb_interface_descriptor_t;

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bEndpointAddress;
    uint8_t  bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
} usb_endpoint_descriptor_t;

/* ------------------------------------------------------------------------- */
/* CDC (Communications Device Class) - PSTN subclass, ACM model              */
/* ------------------------------------------------------------------------- */

#define USB_CDC_SUBCLASS_ACM                0x02
#define USB_CDC_PROTOCOL_NONE               0x00
#define USB_CDC_PROTOCOL_AT_V250            0x01

/* Functional descriptor subtypes (CDC 1.2 table 13) */
#define USB_CDC_FUNC_HEADER                 0x00
#define USB_CDC_FUNC_CALL_MANAGEMENT        0x01
#define USB_CDC_FUNC_ACM                    0x02
#define USB_CDC_FUNC_UNION                  0x06
#define USB_CDC_FUNC_ETHERNET_NETWORKING    0x0F
#define USB_CDC_FUNC_NCM                    0x1A

/* ACM functional descriptor bmCapabilities */
#define USB_CDC_ACM_CAP_COMM_FEATURE        0x01
#define USB_CDC_ACM_CAP_LINE_CODING         0x02
#define USB_CDC_ACM_CAP_SEND_BREAK          0x04
#define USB_CDC_ACM_CAP_NETWORK_CONNECTION  0x08

/* Class requests (PSTN 1.2 table 13) */
#define USB_CDC_REQUEST_SEND_ENCAPSULATED_COMMAND   0x00
#define USB_CDC_REQUEST_GET_ENCAPSULATED_RESPONSE   0x01
#define USB_CDC_REQUEST_SET_COMM_FEATURE            0x02
#define USB_CDC_REQUEST_GET_COMM_FEATURE            0x03
#define USB_CDC_REQUEST_CLEAR_COMM_FEATURE          0x04
#define USB_CDC_REQUEST_SET_LINE_CODING             0x20
#define USB_CDC_REQUEST_GET_LINE_CODING             0x21
#define USB_CDC_REQUEST_SET_CONTROL_LINE_STATE      0x22
#define USB_CDC_REQUEST_SEND_BREAK                  0x23

/* Class notifications (CDC 1.2 table 20, PSTN 1.2 table 30) */
#define USB_CDC_NOTIFY_NETWORK_CONNECTION   0x00
#define USB_CDC_NOTIFY_RESPONSE_AVAILABLE   0x01
#define USB_CDC_NOTIFY_SERIAL_STATE         0x20
#define USB_CDC_NOTIFY_CONNECTION_SPEED_CHANGE  0x2A

/* SET_CONTROL_LINE_STATE wValue bits */
#define USB_CDC_CONTROL_LINE_DTR            0x01
#define USB_CDC_CONTROL_LINE_RTS            0x02

/* SERIAL_STATE bitmap (PSTN 1.2 table 31) */
#define USB_CDC_SERIAL_STATE_DCD            0x01
#define USB_CDC_SERIAL_STATE_DSR            0x02
#define USB_CDC_SERIAL_STATE_BREAK          0x04
#define USB_CDC_SERIAL_STATE_RING           0x08
#define USB_CDC_SERIAL_STATE_FRAMING_ERROR  0x10
#define USB_CDC_SERIAL_STATE_PARITY_ERROR   0x20
#define USB_CDC_SERIAL_STATE_OVERRUN        0x40

typedef struct __attribute__((packed)) {
    uint32_t dwDTERate;
    uint8_t  bCharFormat;       /* 0 = 1 stop bit, 1 = 1.5, 2 = 2 */
    uint8_t  bParityType;       /* 0 none, 1 odd, 2 even, 3 mark, 4 space */
    uint8_t  bDataBits;         /* 5, 6, 7, 8 or 16 */
} usb_cdc_line_coding_t;

#define USB_CDC_STOP_BITS_1         0
#define USB_CDC_STOP_BITS_1_5       1
#define USB_CDC_STOP_BITS_2         2

#define USB_CDC_PARITY_NONE         0
#define USB_CDC_PARITY_ODD          1
#define USB_CDC_PARITY_EVEN         2
#define USB_CDC_PARITY_MARK         3
#define USB_CDC_PARITY_SPACE        4

/* Notification header, followed by the notification payload */
typedef struct __attribute__((packed)) {
    uint8_t  bmRequestType;
    uint8_t  bNotification;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} usb_cdc_notification_t;

/* ------------------------------------------------------------------------- */
/* CDC - Network Control Model (NCM 1.0) and the ECM descriptors it reuses    */
/* ------------------------------------------------------------------------- */

/* Interface codes. The communication interface is CDC with the NCM
 * subclass; the data interface is CDC-Data with the "network transfer
 * block" protocol, which is what tells the host the bulk endpoints carry
 * NTBs rather than a raw byte stream (NCM 1.0 section 4). */
#define USB_CDC_SUBCLASS_ECM                0x06
#define USB_CDC_SUBCLASS_NCM                0x0D
#define USB_CDC_DATA_PROTOCOL_NONE          0x00
#define USB_CDC_DATA_PROTOCOL_NTB           0x01

/* Functional descriptor lengths (CDC 1.2 section 5.2.3, NCM 1.0 table 5-2) */
#define USB_CDC_ETHERNET_FUNC_LENGTH        13
#define USB_CDC_NCM_FUNC_LENGTH             6

#define USB_CDC_NCM_BCD_VERSION             0x0100

/* bmNetworkCapabilities (NCM 1.0 table 5-3). Everything beyond the
 * mandatory packet filter is optional and this library declares none of it. */
#define USB_NCM_CAP_ETHERNET_PACKET_FILTER  0x01
#define USB_NCM_CAP_NET_ADDRESS             0x02
#define USB_NCM_CAP_ENCAPSULATED_COMMAND    0x04
#define USB_NCM_CAP_MAX_DATAGRAM_SIZE       0x08
#define USB_NCM_CAP_CRC_MODE                0x10
#define USB_NCM_CAP_NTB_INPUT_SIZE_8        0x20

/* Class requests (NCM 1.0 table 6-2; 0x40 to 0x44 come from ECM 1.2) */
#define USB_NCM_REQUEST_SET_ETHERNET_MULTICAST_FILTERS  0x40
#define USB_NCM_REQUEST_SET_ETHERNET_PM_FILTER          0x41
#define USB_NCM_REQUEST_GET_ETHERNET_PM_FILTER          0x42
#define USB_NCM_REQUEST_SET_ETHERNET_PACKET_FILTER      0x43
#define USB_NCM_REQUEST_GET_ETHERNET_STATISTIC          0x44
#define USB_NCM_REQUEST_GET_NTB_PARAMETERS              0x80
#define USB_NCM_REQUEST_GET_NET_ADDRESS                 0x81
#define USB_NCM_REQUEST_SET_NET_ADDRESS                 0x82
#define USB_NCM_REQUEST_GET_NTB_FORMAT                  0x83
#define USB_NCM_REQUEST_SET_NTB_FORMAT                  0x84
#define USB_NCM_REQUEST_GET_NTB_INPUT_SIZE              0x85
#define USB_NCM_REQUEST_SET_NTB_INPUT_SIZE              0x86
#define USB_NCM_REQUEST_GET_MAX_DATAGRAM_SIZE           0x87
#define USB_NCM_REQUEST_SET_MAX_DATAGRAM_SIZE           0x88
#define USB_NCM_REQUEST_GET_CRC_MODE                    0x89
#define USB_NCM_REQUEST_SET_CRC_MODE                    0x8A

/* SET_ETHERNET_PACKET_FILTER wValue (ECM 1.2 table 8) */
#define USB_NCM_PACKET_FILTER_PROMISCUOUS   0x01
#define USB_NCM_PACKET_FILTER_ALL_MULTICAST 0x02
#define USB_NCM_PACKET_FILTER_DIRECTED      0x04
#define USB_NCM_PACKET_FILTER_BROADCAST     0x08
#define USB_NCM_PACKET_FILTER_MULTICAST     0x10

/* GET/SET_NTB_FORMAT wValue, and bmNtbFormatsSupported in the NTB
 * parameter structure (NCM 1.0 sections 6.2.5 and 6.2.1) */
#define USB_NCM_NTB_FORMAT_16               0x0000
#define USB_NCM_NTB_FORMAT_32               0x0001
#define USB_NCM_NTB_FORMAT_16_SUPPORTED     0x0001
#define USB_NCM_NTB_FORMAT_32_SUPPORTED     0x0002

/* The NTB parameter structure GET_NTB_PARAMETERS returns (NCM 1.0
 * table 6-3): wLength, bmNtbFormatsSupported, the four IN parameters,
 * wReserved, and the five OUT parameters. */
#define USB_NCM_NTB_PARAMETERS_LENGTH       28

/* dwNtbInMaxSize and dwNtbOutMaxSize may not be smaller than this
 * (NCM 1.0 table 6-3) */
#define USB_NCM_NTB_MIN_SIZE                2048

/* NTB-16 framing (NCM 1.0 section 3.2). The signatures are four ASCII
 * characters read as a little-endian 32-bit word: "NCMH" for the transfer
 * block header, "NCM0" and "NCM1" for a datagram pointer table without and
 * with per-datagram CRCs. */
#define USB_NCM_NTH16_SIGNATURE             0x484D434Eu     /* "NCMH" */
#define USB_NCM_NDP16_SIGNATURE_NO_CRC      0x304D434Eu     /* "NCM0" */
#define USB_NCM_NDP16_SIGNATURE_CRC         0x314D434Eu     /* "NCM1" */

/* NTH16: dwSignature, wHeaderLength, wSequence, wBlockLength, wNdpIndex */
#define USB_NCM_NTH16_LENGTH                12

/* NDP16: dwSignature, wLength, wNextNdpIndex, then (wDatagramIndex,
 * wDatagramLength) pairs, the last of which is a zero terminator */
#define USB_NCM_NDP16_HEADER_LENGTH         8
#define USB_NCM_NDP16_ENTRY_LENGTH          4

/* The header, one datagram entry and the zero entry that terminates the
 * table: NCM 1.0 section 3.3.1 puts the minimum wLength at 16, so a table
 * with no room for a datagram is not a table */
#define USB_NCM_NDP16_MIN_LENGTH            (USB_NCM_NDP16_HEADER_LENGTH + 2 * USB_NCM_NDP16_ENTRY_LENGTH)

/* Both sides must place datagrams and NDPs on 4-byte boundaries, which is
 * what this library advertises in the NTB parameter structure */
/* Reported as wNdpInDivisor, wNdpInAlignment, wNdpOutDivisor and
 * wNdpOutAlignment. The specification permits 1, but Windows update
 * KB5124008 (September 2026) enabled a check in usbncm.sys requiring the
 * divisors to be at least 4, a power of 2, and no larger than the NTB size:
 * TinyUSB's hardcoded 1 failed it with Code 10 on hosts where it had worked
 * for years (tinyusb issues 3913 and 3916, pico-sdk issue 3305). Do not
 * lower this to save alignment padding, however legal that would be - see
 * docs/DESIGN.md under NTB framing. */
#define USB_NCM_ALIGNMENT                   4

/* A MAC address, as six bytes and as the 12-character uppercase hexadecimal
 * string descriptor iMACAddress points at (ECM 1.2 section 5.4) */
#define USB_NCM_MAC_ADDRESS_BYTES           6
#define USB_NCM_MAC_ADDRESS_CHARS           (2 * USB_NCM_MAC_ADDRESS_BYTES)

/* First octet of a MAC address: bit 0 marks a multicast (group) address and
 * must be clear for a station address; bit 1 marks a locally administered
 * address, which anything not assigned from an IEEE OUI must set. */
#define USB_NCM_MAC_MULTICAST_BIT           0x01
#define USB_NCM_MAC_LOCAL_BIT               0x02

/* CONNECTION_SPEED_CHANGE payload (CDC 1.2 table 69) */
typedef struct __attribute__((packed)) {
    uint32_t DLBitRate;         /* device to host, bits per second */
    uint32_t ULBitRate;         /* host to device, bits per second */
} usb_cdc_connection_speed_t;

/* ------------------------------------------------------------------------- */
/* HID (Human Interface Device) class                                        */
/* ------------------------------------------------------------------------- */

#define USB_HID_SUBCLASS_NONE               0x00
#define USB_HID_SUBCLASS_BOOT               0x01

#define USB_HID_PROTOCOL_NONE               0x00
#define USB_HID_PROTOCOL_KEYBOARD           0x01
#define USB_HID_PROTOCOL_MOUSE              0x02

#define USB_HID_DESCRIPTOR_TYPE_HID         0x21
#define USB_HID_DESCRIPTOR_TYPE_REPORT      0x22
#define USB_HID_DESCRIPTOR_TYPE_PHYSICAL    0x23

/* Class requests (HID 1.11 section 7.2) */
#define USB_HID_REQUEST_GET_REPORT          0x01
#define USB_HID_REQUEST_GET_IDLE            0x02
#define USB_HID_REQUEST_GET_PROTOCOL        0x03
#define USB_HID_REQUEST_SET_REPORT          0x09
#define USB_HID_REQUEST_SET_IDLE            0x0A
#define USB_HID_REQUEST_SET_PROTOCOL        0x0B

/* Report types used in GET_REPORT / SET_REPORT wValue high byte */
#define USB_HID_REPORT_TYPE_INPUT           0x01
#define USB_HID_REPORT_TYPE_OUTPUT          0x02
#define USB_HID_REPORT_TYPE_FEATURE         0x03

/* SET_PROTOCOL wValue */
#define USB_HID_PROTOCOL_MODE_BOOT          0x00
#define USB_HID_PROTOCOL_MODE_REPORT        0x01

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdHID;
    uint8_t  bCountryCode;
    uint8_t  bNumDescriptors;
    uint8_t  bReportDescriptorType;
    uint16_t wReportDescriptorLength;
} usb_hid_descriptor_t;

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_STD_H */
