/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * CDC/NCM class driver (USB CDC 1.2 with the NCM 1.0 subclass): descriptors,
 * NTB-16 framing in both directions, the class requests a network interface
 * needs, link notifications, and the data path between the application's
 * Ethernet frames and the bulk endpoints.
 *
 * Why NCM carries a framing layer at all: a full-speed bulk endpoint moves
 * 64 bytes per packet, so one Ethernet frame per USB transfer would spend
 * most of the bus on per-transfer overhead. NCM therefore packs several
 * frames into one "network transfer block" (NTB), which is a 12-byte header
 * (NTH16), one or more datagram pointer tables (NDP16), and the frames
 * themselves, all located by explicit byte offsets (NCM 1.0 section 3.2).
 * Only the 16-bit format is implemented here; NTB-32 buys nothing on a
 * device whose blocks are a couple of kilobytes.
 *
 * The two interfaces this function occupies are not symmetrical. The
 * communication interface carries an interrupt IN endpoint for link
 * notifications and exists for the whole life of the configuration. The
 * data interface has two alternate settings: setting 0 with no endpoints at
 * all, and setting 1 with the bulk pair. A host that is not using the
 * network leaves it on setting 0 so that the device's bulk endpoints cost
 * the bus nothing (CDC 1.2 section 3.4.1). That is why the bulk endpoints
 * are opened and closed in control_request() rather than in configured().
 *
 * Everything host-supplied in a received NTB is treated as hostile: all
 * offsets and lengths are bounds-checked against the block before use and
 * the NDP chain is required to move strictly forwards, so no malformed
 * block can make this code read outside its own buffer or loop. A block
 * that fails any check is counted and dropped whole.
 */

#include <string.h>

#include "usb_ncm.h"
#include "usb_class.h"
#include "usb_device.h"
#include "../core/usb_platform.h"

#if !defined(PICO_USB_HOST_TEST)
#include "pico/unique_id.h"
#else
#define PICO_UNIQUE_BOARD_ID_SIZE_BYTES 8
#endif

/* CONNECTION_SPEED_CHANGE is the longest notification: an 8-byte header and
 * an 8-byte payload */
#define NCM_NOTIFICATION_PACKET_SIZE    16
#define NCM_BULK_PACKET_SIZE            64
#define NCM_ETHERNET_HEADER_LENGTH      14
#define NCM_NOTIFICATION_INTERVAL_MS    16

#define NCM_CDC_BCD_VERSION             0x0120

/* Functional descriptor sizes (CDC 1.2 section 5.2.3) */
#define NCM_HEADER_LENGTH               5
#define NCM_UNION_LENGTH                5

/* Where the NTH16 ends and the first datagram may start */
#define NCM_TX_FIRST_DATAGRAM_OFFSET    USB_NCM_NTH16_LENGTH

/* Entries in a transmitted NDP16: one per frame, plus the zero terminator */
#define NCM_TX_NDP_LENGTH(datagrams) \
    (USB_NCM_NDP16_HEADER_LENGTH + USB_NCM_NDP16_ENTRY_LENGTH * ((datagrams) + 1))

/* A received block may not chain more NDPs than it could hold datagrams */
#define NCM_RX_MAX_NDPS                 (PICO_USB_NCM_MAX_DATAGRAMS_OUT + 1)

/* Each frame in the transmit queue is preceded by a two-byte word holding
 * its length and a fixed tag in the top four bits. The tag is what lets the
 * interrupt notice a queue that has lost its framing - which it can, if the
 * interrupt clears the queue for a new data session in the middle of the
 * application writing the length and then the body - and recover by
 * dropping it, rather than reading a frame body as a length and never
 * transmitting again. */
#define NCM_TX_QUEUE_HEADER             2
#define NCM_TX_QUEUE_TAG                0xA000u
#define NCM_TX_QUEUE_TAG_MASK           0xF000u
#define NCM_TX_QUEUE_LENGTH_MASK        0x0FFFu

#define IS_POWER_OF_TWO(n)              ((n) != 0 && ((n) & ((n) - 1)) == 0)
#define NCM_ALIGN_UP(n)                 (((n) + (USB_NCM_ALIGNMENT - 1)) & ~(USB_NCM_ALIGNMENT - 1))

_Static_assert(PICO_USB_NCM_NTB_IN_SIZE >= USB_NCM_NTB_MIN_SIZE,
               "PICO_USB_NCM_NTB_IN_SIZE is below the NCM 1.0 minimum of 2048");
_Static_assert(PICO_USB_NCM_NTB_OUT_SIZE >= USB_NCM_NTB_MIN_SIZE,
               "PICO_USB_NCM_NTB_OUT_SIZE is below the NCM 1.0 minimum of 2048");

/* NTB-16 cannot describe a longer block, and the sizes are held in 16 bits:
 * 65536 would wrap to 0 and every frame be dropped */
_Static_assert(PICO_USB_NCM_NTB_IN_SIZE <= 0xFFFF, "PICO_USB_NCM_NTB_IN_SIZE must not exceed 65535 (NTB-16)");
_Static_assert(PICO_USB_NCM_NTB_OUT_SIZE <= 0xFFFF, "PICO_USB_NCM_NTB_OUT_SIZE must not exceed 65535 (NTB-16)");

/* One frame of the full MTU, with its pointer table, must always fit in a
 * transmitted block, or a frame that size could never be sent at all */
_Static_assert(NCM_ALIGN_UP(NCM_TX_FIRST_DATAGRAM_OFFSET + PICO_USB_NCM_MTU) + NCM_TX_NDP_LENGTH(1)
                   <= PICO_USB_NCM_NTB_IN_SIZE,
               "PICO_USB_NCM_NTB_IN_SIZE is too small for one frame of PICO_USB_NCM_MTU bytes");
_Static_assert(USB_NCM_NTH16_LENGTH + PICO_USB_NCM_MTU + USB_NCM_NDP16_MIN_LENGTH
                   <= PICO_USB_NCM_NTB_OUT_SIZE,
               "PICO_USB_NCM_NTB_OUT_SIZE is too small for one frame of PICO_USB_NCM_MTU bytes");

_Static_assert(IS_POWER_OF_TWO(PICO_USB_NCM_TX_QUEUE_SIZE),
               "PICO_USB_NCM_TX_QUEUE_SIZE must be a power of two");
_Static_assert(PICO_USB_NCM_TX_QUEUE_SIZE >= PICO_USB_NCM_MTU + NCM_TX_QUEUE_HEADER,
               "PICO_USB_NCM_TX_QUEUE_SIZE must hold one frame of PICO_USB_NCM_MTU bytes");

_Static_assert(PICO_USB_NCM_MAX_DATAGRAMS_IN >= 1 && PICO_USB_NCM_MAX_DATAGRAMS_IN <= 255,
               "PICO_USB_NCM_MAX_DATAGRAMS_IN must be between 1 and 255");
_Static_assert(PICO_USB_NCM_MAX_DATAGRAMS_OUT >= 1 && PICO_USB_NCM_MAX_DATAGRAMS_OUT <= 255,
               "PICO_USB_NCM_MAX_DATAGRAMS_OUT must be between 1 and 255");

_Static_assert(PICO_USB_NCM_MTU <= NCM_TX_QUEUE_LENGTH_MASK,
               "PICO_USB_NCM_MTU must fit in the transmit queue's length field");
_Static_assert(USB_NCM_RX_DESCRIPTOR_STORAGE >= USB_NCM_RX_DESCRIPTOR_BYTES,
               "PICO_USB_NCM_MAX_DATAGRAMS_OUT needs more descriptor storage");

/* ------------------------------------------------------------------------- */
/* Little-endian field access                                                */
/* ------------------------------------------------------------------------- */

/* NTB fields are little-endian and only 4-byte aligned, and a received
 * block is host-supplied data that may claim any alignment at all. Reading
 * and writing them a byte at a time keeps every access aligned and makes
 * the wire format obvious at the point of use. */

static uint16_t read_u16(const uint8_t *p) {
    return (uint16_t) (p[0] | ((uint16_t) p[1] << 8));
}

static uint32_t read_u32(const uint8_t *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static void write_u16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t) value;
    p[1] = (uint8_t) (value >> 8);
}

static void write_u32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t) value;
    p[1] = (uint8_t) (value >> 8);
    p[2] = (uint8_t) (value >> 16);
    p[3] = (uint8_t) (value >> 24);
}

/* ------------------------------------------------------------------------- */
/* MAC address                                                               */
/* ------------------------------------------------------------------------- */

/* NCM carries the MAC address as a string descriptor of twelve uppercase
 * hexadecimal characters (ECM 1.2 section 5.4), not as six bytes */
static void mac_build_string(usb_ncm_t *ncm) {
    static const char digits[] = "0123456789ABCDEF";

    for (uint8_t i = 0; i < USB_NCM_MAC_ADDRESS_BYTES; i++) {
        ncm->mac_string[2 * i] = digits[ncm->mac_address[i] >> 4];
        ncm->mac_string[2 * i + 1] = digits[ncm->mac_address[i] & 0x0F];
    }

    ncm->mac_string[USB_NCM_MAC_ADDRESS_CHARS] = '\0';
}

static bool mac_is_usable(const uint8_t *mac) {
    uint8_t bits = 0;

    for (uint8_t i = 0; i < USB_NCM_MAC_ADDRESS_BYTES; i++) {
        bits |= mac[i];
    }

    /* All zeroes means "not set"; an odd first octet is a multicast address
     * and cannot be a station address */
    return bits != 0 && (mac[0] & USB_NCM_MAC_MULTICAST_BIT) == 0;
}

/* The board's unique id, which is 64 bits, folded into the low 40 bits of
 * the address. The first octet is ours to choose: the multicast bit must be
 * clear and the locally-administered bit set, because this address comes
 * from no IEEE organisationally unique identifier.
 *
 * The Pico SDK reads the unique id into a static before main() runs - from
 * the QSPI flash chip on RP2040, from chip information held in OTP on
 * RP2350 - so pico_get_unique_board_id() is a copy out of RAM and touches
 * no hardware. Nothing in this driver, at any time, reaches the flash. */
static void mac_derive_from_unique_id(usb_ncm_t *ncm) {
    uint8_t id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES];

#if defined(PICO_USB_HOST_TEST)
    for (uint8_t i = 0; i < sizeof(id); i++) {
        id[i] = (uint8_t) (0xA0 + i);
    }
#else
    pico_unique_board_id_t board_id;

    pico_get_unique_board_id(&board_id);
    memcpy(id, board_id.id, sizeof(id));
#endif

    ncm->mac_address[0] = USB_NCM_MAC_LOCAL_BIT;

    /* The last five bytes of the id vary the most between boards */
    for (uint8_t i = 1; i < USB_NCM_MAC_ADDRESS_BYTES; i++) {
        ncm->mac_address[i] = id[sizeof(id) - USB_NCM_MAC_ADDRESS_BYTES + i];
    }
}

static void mac_init(usb_ncm_t *ncm) {
    if (mac_is_usable(ncm->config.mac_address)) {
        memcpy(ncm->mac_address, ncm->config.mac_address, sizeof(ncm->mac_address));
    } else {
        mac_derive_from_unique_id(ncm);
    }

    mac_build_string(ncm);
}

/* ------------------------------------------------------------------------- */
/* Descriptors                                                               */
/* ------------------------------------------------------------------------- */

static uint16_t write_functional_header(uint8_t *buf) {
    buf[0] = NCM_HEADER_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_HEADER;
    write_u16(buf + 3, NCM_CDC_BCD_VERSION);

    return NCM_HEADER_LENGTH;
}

static uint16_t write_functional_union(uint8_t *buf, uint8_t comm_interface, uint8_t data_interface) {
    buf[0] = NCM_UNION_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_UNION;
    buf[3] = comm_interface;
    buf[4] = data_interface;

    return NCM_UNION_LENGTH;
}

/* The Ethernet Networking functional descriptor is ECM's, which NCM reuses
 * unchanged (NCM 1.0 section 5.2.1). wMaxSegmentSize is the largest frame
 * the host may send; the statistics bitmap and the two filter counts are
 * all zero because none of those optional features is implemented. */
static uint16_t write_functional_ethernet(uint8_t *buf, uint8_t mac_string_index) {
    buf[0] = USB_CDC_ETHERNET_FUNC_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_ETHERNET_NETWORKING;
    buf[3] = mac_string_index;
    write_u32(buf + 4, 0);                          /* bmEthernetStatistics */
    write_u16(buf + 8, PICO_USB_NCM_MTU);           /* wMaxSegmentSize */
    write_u16(buf + 10, 0);                         /* wNumberMCFilters */
    buf[12] = 0;                                    /* bNumberPowerFilters */

    return USB_CDC_ETHERNET_FUNC_LENGTH;
}

/* bmNetworkCapabilities declares only SET_ETHERNET_PACKET_FILTER, which is
 * mandatory. CRC mode, the network address requests, encapsulated commands,
 * the maximum datagram size requests and the 8-byte form of
 * SET_NTB_INPUT_SIZE are all optional and all absent, so a host must not
 * ask for them (NCM 1.0 table 5-3). */
static uint16_t write_functional_ncm(uint8_t *buf) {
    buf[0] = USB_CDC_NCM_FUNC_LENGTH;
    buf[1] = USB_DESCRIPTOR_TYPE_CS_INTERFACE;
    buf[2] = USB_CDC_FUNC_NCM;
    write_u16(buf + 3, USB_CDC_NCM_BCD_VERSION);
    buf[5] = USB_NCM_CAP_ETHERNET_PACKET_FILTER;

    return USB_CDC_NCM_FUNC_LENGTH;
}

#define NCM_DESCRIPTORS_LENGTH ( \
    sizeof(usb_interface_association_descriptor_t) + \
    sizeof(usb_interface_descriptor_t) + \
    NCM_HEADER_LENGTH + NCM_UNION_LENGTH + USB_CDC_ETHERNET_FUNC_LENGTH + USB_CDC_NCM_FUNC_LENGTH + \
    sizeof(usb_endpoint_descriptor_t) + \
    2 * sizeof(usb_interface_descriptor_t) + \
    2 * sizeof(usb_endpoint_descriptor_t))

static uint16_t build_communication_interface(usb_ncm_t *ncm, uint8_t *buf, uint8_t name_index,
                                              uint8_t mac_string_index) {
    uint16_t offset = 0;

    offset = (uint16_t) (offset + usb_descriptor_write_interface(buf + offset, ncm->comm_interface, 0, 1,
                                                                 USB_CLASS_CDC, USB_CDC_SUBCLASS_NCM,
                                                                 USB_CDC_PROTOCOL_NONE, name_index));
    offset = (uint16_t) (offset + write_functional_header(buf + offset));
    offset = (uint16_t) (offset + write_functional_union(buf + offset, ncm->comm_interface, ncm->data_interface));
    offset = (uint16_t) (offset + write_functional_ethernet(buf + offset, mac_string_index));
    offset = (uint16_t) (offset + write_functional_ncm(buf + offset));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, ncm->notification_address,
                                                                USB_TRANSFER_TYPE_INTERRUPT,
                                                                NCM_NOTIFICATION_PACKET_SIZE,
                                                                NCM_NOTIFICATION_INTERVAL_MS));

    return offset;
}

/* Alternate setting 0 has no endpoints, so a host that is not using the
 * network reserves no bulk bandwidth; setting 1 has the bulk pair. Both
 * settings are described, one after the other, in the one configuration
 * descriptor (USB 2.0 section 9.6.5). */
static uint16_t build_data_interface(usb_ncm_t *ncm, uint8_t *buf) {
    uint16_t offset = 0;

    offset = (uint16_t) (offset + usb_descriptor_write_interface(buf + offset, ncm->data_interface, 0, 0,
                                                                 USB_CLASS_CDC_DATA, 0,
                                                                 USB_CDC_DATA_PROTOCOL_NTB, 0));
    offset = (uint16_t) (offset + usb_descriptor_write_interface(buf + offset, ncm->data_interface, 1, 2,
                                                                 USB_CLASS_CDC_DATA, 0,
                                                                 USB_CDC_DATA_PROTOCOL_NTB, 0));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, ncm->out_address,
                                                                USB_TRANSFER_TYPE_BULK, NCM_BULK_PACKET_SIZE, 0));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, ncm->in_address,
                                                                USB_TRANSFER_TYPE_BULK, NCM_BULK_PACKET_SIZE, 0));

    return offset;
}

static uint16_t ncm_build_descriptors(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface) {
    usb_ncm_t *ncm = instance;
    uint8_t notification_number;
    uint8_t data_number;
    uint8_t name_index;
    uint8_t mac_string_index;
    uint16_t offset = 0;

    if (max_len < NCM_DESCRIPTORS_LENGTH) {
        return 0;
    }

    ncm->comm_interface = first_interface;
    ncm->data_interface = (uint8_t) (first_interface + 1);
    notification_number = usb_endpoint_allocate_number();
    data_number = usb_endpoint_allocate_number();

    /* No endpoint numbers left: too many class instances for the controller */
    if (notification_number == 0 || data_number == 0) {
        return 0;
    }

    ncm->notification_address = (uint8_t) (notification_number | USB_ENDPOINT_DIRECTION_IN);
    ncm->in_address = (uint8_t) (data_number | USB_ENDPOINT_DIRECTION_IN);
    ncm->out_address = (uint8_t) (usb_endpoint_number(ncm->in_address) | USB_ENDPOINT_DIRECTION_OUT);

    name_index = usb_descriptor_add_string(ncm->config.name);
    mac_string_index = usb_descriptor_add_string(ncm->mac_string);

    /* The association groups the two interfaces into one function, which is
     * how a host knows the data interface belongs to this NCM function and
     * not to some other class */
    offset = (uint16_t) (offset + usb_descriptor_write_interface_association(buf + offset, ncm->comm_interface, 2,
                                                                            USB_CLASS_CDC, USB_CDC_SUBCLASS_NCM,
                                                                            USB_CDC_PROTOCOL_NONE, name_index));
    offset = (uint16_t) (offset + build_communication_interface(ncm, buf + offset, name_index, mac_string_index));
    offset = (uint16_t) (offset + build_data_interface(ncm, buf + offset));

    return offset;
}

/* ------------------------------------------------------------------------- */
/* Transmit: building an NTB from the queued frames                          */
/* ------------------------------------------------------------------------- */

/* Length of the frame at the front of the transmit queue, or 0 if there is
 * not a whole one there yet. usb_ncm_write_frame() writes the length word
 * before the frame body, so the length can be visible a moment before the
 * bytes it describes.
 *
 * A word without the tag, or with a length no frame could have, means the
 * queue has lost its framing. The only way that can happen is the interrupt
 * clearing the queue for a new data session between the application's two
 * writes; rather than read a frame body as a length and transmit nonsense
 * for ever, the queue is dropped and counted. */
static uint16_t tx_peek_frame_length(usb_ncm_t *ncm) {
    uint8_t header[NCM_TX_QUEUE_HEADER];
    uint16_t word;
    uint16_t len;

    if (usb_ring_buffer_peek(&ncm->tx_queue, header, sizeof(header)) < sizeof(header)) {
        return 0;
    }

    word = read_u16(header);
    len = (uint16_t) (word & NCM_TX_QUEUE_LENGTH_MASK);

    if ((word & NCM_TX_QUEUE_TAG_MASK) != NCM_TX_QUEUE_TAG || len == 0 || len > PICO_USB_NCM_MTU) {
        usb_ring_buffer_clear(&ncm->tx_queue);
        ncm->tx_frames_dropped++;
        return 0;
    }

    if (usb_ring_buffer_count(&ncm->tx_queue) < (uint32_t) len + NCM_TX_QUEUE_HEADER) {
        return 0;
    }

    return len;
}

/* Would a frame of len bytes still fit in the block being built, pointer
 * table and terminating entry included? Bounded by what the host last
 * agreed to receive, not by the buffer, so that a host asking for smaller
 * blocks than this build was configured with gets them. */
static bool tx_frame_fits(const usb_ncm_t *ncm, uint16_t cursor, uint8_t datagrams, uint16_t len) {
    uint32_t index = NCM_ALIGN_UP(cursor);
    uint32_t end = index + len;
    uint32_t needed = NCM_ALIGN_UP(end) + NCM_TX_NDP_LENGTH(datagrams + 1);

    return needed <= ncm->ntb_in_size;
}

static void tx_write_nth16(usb_ncm_t *ncm, uint16_t block_length, uint16_t ndp_index) {
    uint8_t *nth = ncm->tx_ntb;

    write_u32(nth, USB_NCM_NTH16_SIGNATURE);
    write_u16(nth + 4, USB_NCM_NTH16_LENGTH);
    write_u16(nth + 6, ncm->tx_sequence++);
    write_u16(nth + 8, block_length);
    write_u16(nth + 10, ndp_index);
}

/* One NDP16 holding every datagram in the block, followed by the zero entry
 * that terminates the table. wNextNdpIndex is 0: this device never chains
 * more than one pointer table into a block. */
static uint16_t tx_write_ndp16(usb_ncm_t *ncm, uint16_t ndp_index, uint8_t datagrams,
                               const uint16_t *index, const uint16_t *length) {
    uint8_t *ndp = ncm->tx_ntb + ndp_index;
    uint16_t ndp_length = (uint16_t) NCM_TX_NDP_LENGTH(datagrams);
    uint16_t offset = USB_NCM_NDP16_HEADER_LENGTH;

    write_u32(ndp, USB_NCM_NDP16_SIGNATURE_NO_CRC);
    write_u16(ndp + 4, ndp_length);
    write_u16(ndp + 6, 0);

    for (uint8_t i = 0; i < datagrams; i++) {
        write_u16(ndp + offset, index[i]);
        write_u16(ndp + offset + 2, length[i]);
        offset = (uint16_t) (offset + USB_NCM_NDP16_ENTRY_LENGTH);
    }

    write_u16(ndp + offset, 0);
    write_u16(ndp + offset + 2, 0);

    return ndp_length;
}

/* Copy one frame out of the queue into the block, at a 4-byte boundary as
 * the NTB parameter structure promises the host. The up-to-three pad bytes
 * that alignment leaves are cleared rather than left holding whatever the
 * last block put there, so nothing of an earlier frame goes out in the gaps
 * between this one's. */
static uint16_t tx_take_frame(usb_ncm_t *ncm, uint16_t cursor, uint16_t len, uint16_t *index) {
    *index = (uint16_t) NCM_ALIGN_UP(cursor);

    memset(ncm->tx_ntb + cursor, 0, (size_t) (*index - cursor));

    usb_ring_buffer_skip(&ncm->tx_queue, NCM_TX_QUEUE_HEADER);
    usb_ring_buffer_read(&ncm->tx_queue, ncm->tx_ntb + *index, len);

    return (uint16_t) (*index + len);
}

/* Pack as many queued frames as will fit into one NTB. Returns false when
 * there is nothing to send. */
static bool tx_build_block(usb_ncm_t *ncm) {
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t cursor = NCM_TX_FIRST_DATAGRAM_OFFSET;
    uint16_t ndp_index;
    uint8_t datagrams = 0;

    while (datagrams < PICO_USB_NCM_MAX_DATAGRAMS_IN) {
        uint16_t len = tx_peek_frame_length(ncm);

        if (len == 0) {
            break;
        }

        if (!tx_frame_fits(ncm, cursor, datagrams, len)) {
            /* The static assertion at the top of this file makes a frame
             * too large for an empty block impossible. If one ever is,
             * drop it rather than let it block the queue for ever. */
            if (datagrams == 0) {
                usb_ring_buffer_skip(&ncm->tx_queue, (uint32_t) len + NCM_TX_QUEUE_HEADER);
                ncm->tx_frames_dropped++;
                continue;
            }
            break;
        }

        cursor = tx_take_frame(ncm, cursor, len, &index[datagrams]);
        length[datagrams] = len;
        datagrams++;
    }

    if (datagrams == 0) {
        return false;
    }

    ndp_index = (uint16_t) NCM_ALIGN_UP(cursor);
    memset(ncm->tx_ntb + cursor, 0, (size_t) (ndp_index - cursor));
    ncm->tx_ntb_len = (uint16_t) (ndp_index + tx_write_ndp16(ncm, ndp_index, datagrams, index, length));
    ncm->tx_ntb_sent = 0;
    tx_write_nth16(ncm, ncm->tx_ntb_len, ndp_index);

    ncm->frames_sent += datagrams;
    ncm->blocks_sent++;

    return true;
}

/* ------------------------------------------------------------------------- */
/* Transmit: streaming the block to the endpoint                             */
/* ------------------------------------------------------------------------- */

/* USB 2.0 section 5.8.3: a bulk transfer ends with a packet shorter than
 * wMaxPacketSize, so a block whose length is an exact multiple of 64 needs
 * an empty packet after it for the host to see the end of the NTB. Windows
 * 10's UsbNcm.sys is the host most particular about this. A block of
 * exactly dwNtbInMaxSize fills the host's read, which ends there: an empty
 * packet after it would complete the host's next read with nothing (Linux's
 * u_ether gadget sends none in this case either). Mirrors the receive side
 * in rx_complete_block(). */
static bool tx_block_needs_zero_length_packet(const usb_ncm_t *ncm, uint16_t block_length) {
    return (block_length % NCM_BULK_PACKET_SIZE) == 0 && block_length < ncm->ntb_in_size;
}

static bool tx_send_next_packet(usb_ncm_t *ncm) {
    uint16_t remaining = (uint16_t) (ncm->tx_ntb_len - ncm->tx_ntb_sent);
    uint16_t chunk = (remaining > NCM_BULK_PACKET_SIZE) ? NCM_BULK_PACKET_SIZE : remaining;

    if (!usb_endpoint_write(ncm->in_ep, ncm->tx_ntb + ncm->tx_ntb_sent, chunk)) {
        return false;
    }

    ncm->tx_ntb_sent = (uint16_t) (ncm->tx_ntb_sent + chunk);

    if (ncm->tx_ntb_sent >= ncm->tx_ntb_len) {
        ncm->tx_zero_length_needed = tx_block_needs_zero_length_packet(ncm, ncm->tx_ntb_len);
        ncm->tx_ntb_len = 0;
        ncm->tx_ntb_sent = 0;
    }

    return true;
}

/* Buffers free now that were not after the last fill are packets the host
 * has read since, or ones a halt or a new data session threw away */
static void tx_count_packets_taken(usb_ncm_t *ncm) {
    uint8_t free_now = usb_endpoint_in_free_buffers(ncm->in_ep);

    if (free_now > ncm->tx_buffers_free) {
        ncm->tx_packets_taken += (uint32_t) (free_now - ncm->tx_buffers_free);
    }
}

/* Keep the two hardware buffers busy: finish the block in flight, then the
 * empty packet it may need, then start another from the queue */
static void tx_fill_endpoint(usb_ncm_t *ncm) {
    tx_count_packets_taken(ncm);

    while (usb_endpoint_in_free_buffers(ncm->in_ep) > 0) {
        if (ncm->tx_ntb_len > 0) {
            if (!tx_send_next_packet(ncm)) {
                break;
            }
            continue;
        }

        if (ncm->tx_zero_length_needed) {
            if (!usb_endpoint_write(ncm->in_ep, NULL, 0)) {
                break;
            }
            ncm->tx_zero_length_needed = false;
            continue;
        }

        if (!tx_build_block(ncm)) {
            break;
        }
    }

    ncm->tx_buffers_free = usb_endpoint_in_free_buffers(ncm->in_ep);
}

static void tx_in_ready(usb_endpoint_t *ep, void *context) {
    (void) ep;
    usb_ncm_t *ncm = context;

    tx_fill_endpoint(ncm);

    if (ncm->callbacks.tx_space_available != NULL) {
        ncm->callbacks.tx_space_available(ncm);
    }
}

/* Halting the endpoint empties both hardware buffers, and clearing the halt
 * restarts at DATA0, so the packets of the block already handed over are
 * gone. Sending the rest would give the host the tail of an NTB whose
 * header it never saw, so the block is abandoned; the frames still in the
 * queue behind it are unaffected and go out in the next one. */
static void tx_halted(usb_endpoint_t *ep, void *context, bool halted) {
    (void) ep;
    usb_ncm_t *ncm = context;

    if (!halted) {
        return;
    }

    if (ncm->tx_ntb_len > 0) {
        ncm->tx_frames_dropped++;
    }

    ncm->tx_ntb_len = 0;
    ncm->tx_ntb_sent = 0;
    ncm->tx_zero_length_needed = false;
}

/* ------------------------------------------------------------------------- */
/* Receive: validating a block the host sent                                 */
/* ------------------------------------------------------------------------- */

/* Everything below works on ncm->rx_ntb[0 .. block_length), where
 * block_length has already been checked against the number of bytes that
 * actually arrived. Every offset taken from the block is checked against
 * block_length before it is used, and all the arithmetic is 32-bit, so a
 * pair of 16-bit fields cannot wrap into a value that passes a check. */

typedef struct {
    uint16_t index;
    uint16_t length;
} ncm_datagram_t;

static bool rx_nth16_is_valid(const uint8_t *block, uint16_t received, uint16_t *block_length,
                              uint16_t *ndp_index) {
    uint16_t length;
    uint16_t ndp;

    if (received < USB_NCM_NTH16_LENGTH) {
        return false;
    }

    if (read_u32(block) != USB_NCM_NTH16_SIGNATURE) {
        return false;
    }

    /* NTB-16 fixes the header at twelve bytes; any other value means the
     * host is not sending the format it agreed to */
    if (read_u16(block + 4) != USB_NCM_NTH16_LENGTH) {
        return false;
    }

    length = read_u16(block + 8);
    ndp = read_u16(block + 10);

    /* NCM 1.0 table 3-1: a block length of zero means the block is ended
     * by a short packet, so it is as long as the transfer was */
    if (length == 0) {
        length = (uint16_t) received;
    }

    /* The block may be shorter than the transfer (trailing padding is
     * allowed) but never longer than the bytes that arrived */
    if (length < USB_NCM_NTH16_LENGTH || length > received) {
        return false;
    }

    /* A pointer table may not sit inside the header, nor run past the end */
    if (ndp < USB_NCM_NTH16_LENGTH || (uint32_t) ndp + USB_NCM_NDP16_MIN_LENGTH > length) {
        return false;
    }

    *block_length = length;
    *ndp_index = ndp;

    return true;
}

static bool rx_datagram_is_valid(uint16_t index, uint16_t length, uint16_t block_length) {
    /* An Ethernet frame is at least its header (NCM 1.0 section 3.3.1
     * takes zero for the end of the table), and at most the MTU */
    if (length < NCM_ETHERNET_HEADER_LENGTH || length > PICO_USB_NCM_MTU) {
        return false;
    }

    /* Frame data cannot overlap the transfer block header, and must end
     * inside the block */
    if (index < USB_NCM_NTH16_LENGTH || (uint32_t) index + length > block_length) {
        return false;
    }

    return true;
}

/* Read one pointer table. Appends to datagrams and returns the offset of
 * the next table, or 0 when this was the last, or rejects the block by
 * returning false. */
static bool rx_read_ndp16(const uint8_t *block, uint16_t block_length, uint16_t ndp_index,
                          ncm_datagram_t *datagrams, uint8_t *count, uint16_t *next_ndp_index) {
    const uint8_t *ndp = block + ndp_index;
    uint16_t ndp_length;
    uint16_t next;
    uint16_t entries;

    if ((uint32_t) ndp_index + USB_NCM_NDP16_MIN_LENGTH > block_length) {
        return false;
    }

    /* "NCM1" is a table with per-datagram CRCs. This device does not
     * declare CRC mode, so the host must not send one. */
    if (read_u32(ndp) != USB_NCM_NDP16_SIGNATURE_NO_CRC) {
        return false;
    }

    ndp_length = read_u16(ndp + 4);
    next = read_u16(ndp + 6);

    if (ndp_length < USB_NCM_NDP16_MIN_LENGTH || (ndp_length % USB_NCM_ALIGNMENT) != 0) {
        return false;
    }

    if ((uint32_t) ndp_index + ndp_length > block_length) {
        return false;
    }

    entries = (uint16_t) ((ndp_length - USB_NCM_NDP16_HEADER_LENGTH) / USB_NCM_NDP16_ENTRY_LENGTH);

    for (uint16_t i = 0; i < entries; i++) {
        uint16_t offset = (uint16_t) (USB_NCM_NDP16_HEADER_LENGTH + i * USB_NCM_NDP16_ENTRY_LENGTH);
        uint16_t index = read_u16(ndp + offset);
        uint16_t length = read_u16(ndp + offset + 2);

        /* A zero entry terminates the table; anything after it is padding */
        if (index == 0 && length == 0) {
            break;
        }

        if (!rx_datagram_is_valid(index, length, block_length)) {
            return false;
        }

        /* More frames than were agreed in wNtbOutMaxDatagrams. Refusing
         * the block is the honest answer: accepting part of it would lose
         * the rest without saying so. */
        if (*count >= PICO_USB_NCM_MAX_DATAGRAMS_OUT) {
            return false;
        }

        datagrams[*count].index = index;
        datagrams[*count].length = length;
        (*count)++;
    }

    /* A chain that does not move strictly forwards would loop for ever */
    if (next != 0 && next <= ndp_index) {
        return false;
    }

    *next_ndp_index = next;

    return true;
}

/* Walk the whole chain of pointer tables. The forward-only rule in
 * rx_read_ndp16() already makes a loop impossible, and the iteration limit
 * here is a second line of defence against one - either rejects a loop on
 * its own. It is also a real limit: a chain of more tables than the block
 * could hold datagrams for is refused, which costs nothing, since such a
 * chain cannot carry more than the agreed number of datagrams anyway and
 * every host seen sends a single table. */
static bool rx_read_datagrams(const uint8_t *block, uint16_t block_length, uint16_t ndp_index,
                              ncm_datagram_t *datagrams, uint8_t *count) {
    *count = 0;

    for (uint8_t ndps = 0; ndps < NCM_RX_MAX_NDPS; ndps++) {
        uint16_t next = 0;

        if (!rx_read_ndp16(block, block_length, ndp_index, datagrams, count, &next)) {
            return false;
        }

        if (next == 0) {
            return *count > 0;
        }

        ndp_index = next;
    }

    return false;
}

/* ------------------------------------------------------------------------- */
/* Receive: delivering the frames                                            */
/* ------------------------------------------------------------------------- */

/* The descriptors of the datagrams waiting to be read go through a ring
 * buffer, which is what keeps the hand-over right with the application on
 * the other core: the interrupt only ever advances the write index, thread
 * code only ever advances the read index, and the barriers either side of
 * the data are inside the ring buffer. An earlier version kept a count and
 * a read index instead, and the interrupt resetting the read index for a
 * new block could leave thread code applying a stale index to it. */

static bool rx_has_pending_datagrams(const usb_ncm_t *ncm) {
    return usb_ring_buffer_count(&ncm->rx_descriptors) >= USB_NCM_RX_DESCRIPTOR_LENGTH;
}

/* The offset and length of the next datagram, without consuming it */
static bool rx_peek_datagram(const usb_ncm_t *ncm, uint16_t *index, uint16_t *length) {
    uint8_t descriptor[USB_NCM_RX_DESCRIPTOR_LENGTH];

    if (usb_ring_buffer_peek(&ncm->rx_descriptors, descriptor, sizeof(descriptor)) < sizeof(descriptor)) {
        return false;
    }

    *index = read_u16(descriptor);
    *length = read_u16(descriptor + 2);

    return true;
}

/* Hand the parsed datagrams over for usb_ncm_read_frame() to collect.
 * Called only with the queue empty, so every descriptor fits; the frames
 * themselves stay where they are in rx_ntb, which the receive path will not
 * overwrite while any of them is still queued. */
static void rx_publish_datagrams(usb_ncm_t *ncm, const ncm_datagram_t *datagrams, uint8_t count) {
    for (uint8_t i = 0; i < count; i++) {
        uint8_t descriptor[USB_NCM_RX_DESCRIPTOR_LENGTH];

        write_u16(descriptor, datagrams[i].index);
        write_u16(descriptor + 2, datagrams[i].length);

        usb_ring_buffer_write(&ncm->rx_descriptors, descriptor, sizeof(descriptor));
    }
}

static void rx_deliver_to_callback(usb_ncm_t *ncm, const ncm_datagram_t *datagrams, uint8_t count) {
    for (uint8_t i = 0; i < count; i++) {
        ncm->callbacks.frame_received(ncm, ncm->rx_ntb + datagrams[i].index, datagrams[i].length);
    }
}

static void rx_start_new_block(usb_ncm_t *ncm) {
    ncm->rx_ntb_len = 0;
    ncm->rx_block_length = 0;
}

/* A complete transfer has arrived in rx_ntb. Validate it, then either push
 * the frames to the callback or leave them for the application to poll.
 *
 * packet_len is the length of the packet that completed it, which says
 * whether the transfer is over: a full-size packet means the host has more
 * to send, so a block refused here swallows the rest rather than reading
 * the middle of it as the start of another block. */
static void rx_complete_block(usb_ncm_t *ncm, uint16_t packet_len) {
    ncm_datagram_t datagrams[PICO_USB_NCM_MAX_DATAGRAMS_OUT];
    uint16_t block_length;
    uint16_t ndp_index;
    uint8_t count = 0;

    if (!rx_nth16_is_valid(ncm->rx_ntb, ncm->rx_ntb_len, &block_length, &ndp_index)
        || !rx_read_datagrams(ncm->rx_ntb, block_length, ndp_index, datagrams, &count)) {
        ncm->rx_blocks_rejected++;

        /* A full last packet means a zero-length packet follows - unless
         * the transfer reached dwNtbOutMaxSize, which the host ends without
         * one. Discarding then would eat the start of the next, good block. */
        ncm->rx_discarding = packet_len >= NCM_BULK_PACKET_SIZE && ncm->rx_ntb_len < PICO_USB_NCM_NTB_OUT_SIZE;
        rx_start_new_block(ncm);
        return;
    }

    ncm->blocks_received++;
    ncm->frames_received += count;
    rx_start_new_block(ncm);

    if (ncm->callbacks.frame_received != NULL) {
        rx_deliver_to_callback(ncm, datagrams, count);
        return;
    }

    rx_publish_datagrams(ncm, datagrams, count);

    if (count > 0 && ncm->callbacks.frames_available != NULL) {
        ncm->callbacks.frames_available(ncm);
    }
}

/* Throw away the rest of a transfer this device cannot use, up to and
 * including its final short packet, so that the next NTB starts clean */
static void rx_discard_rest_of_transfer(usb_ncm_t *ncm, uint16_t len) {
    ncm->rx_blocks_rejected++;
    ncm->rx_discarding = len >= NCM_BULK_PACKET_SIZE;
    rx_start_new_block(ncm);
}

static bool rx_block_is_complete(const usb_ncm_t *ncm, uint16_t len) {
    /* A short or empty packet ends the bulk transfer (USB 2.0 section
     * 5.8.3), and a block whose length the header has already told us is
     * complete as soon as that many bytes have arrived - the empty packet
     * the host sends after a block that is a multiple of 64 bytes then
     * arrives with nothing accumulated and is ignored. A transfer of
     * dwNtbOutMaxSize ends with neither (NCM 1.0 table 3-1), which is how a
     * block of that size with no length in its header ends. */
    return len < NCM_BULK_PACKET_SIZE
           || (ncm->rx_block_length != 0 && ncm->rx_ntb_len >= ncm->rx_block_length)
           || ncm->rx_ntb_len >= PICO_USB_NCM_NTB_OUT_SIZE;
}

/* A full packet took the transfer past the end of the block: the host is
 * padding it, and the padding runs on to a short packet. A transfer that
 * has reached dwNtbOutMaxSize is over without one. */
static bool rx_transfer_runs_past_block(const usb_ncm_t *ncm, uint16_t len) {
    return len >= NCM_BULK_PACKET_SIZE
           && ncm->rx_block_length != 0 && ncm->rx_ntb_len > ncm->rx_block_length
           && ncm->rx_ntb_len < PICO_USB_NCM_NTB_OUT_SIZE;
}

static bool rx_out_packet(usb_endpoint_t *ep, void *context, const uint8_t *data, uint16_t len) {
    usb_ncm_t *ncm = context;

    /* Frames from the last block are still waiting to be read, and they
     * live in this buffer. Holding the packet NAKs the host until the
     * application has made room, so nothing is lost. The endpoint offers a
     * refused packet twice in a row, the second time already held: count
     * the refusal once. */
    if (rx_has_pending_datagrams(ncm)) {
        if (!usb_endpoint_out_is_held(ep)) {
            ncm->rx_frames_refused++;
        }
        return false;
    }

    if (ncm->rx_discarding) {
        ncm->rx_discarding = len >= NCM_BULK_PACKET_SIZE;
        return true;
    }

    /* An empty packet with nothing accumulated is just the tail of the
     * previous transfer */
    if (len == 0 && ncm->rx_ntb_len == 0) {
        return true;
    }

    /* More than dwNtbOutMaxSize, which the host was told in
     * GET_NTB_PARAMETERS. Nothing useful can be done with the transfer. */
    if ((uint32_t) ncm->rx_ntb_len + len > PICO_USB_NCM_NTB_OUT_SIZE) {
        rx_discard_rest_of_transfer(ncm, len);
        return true;
    }

    memcpy(ncm->rx_ntb + ncm->rx_ntb_len, data, len);
    ncm->rx_ntb_len = (uint16_t) (ncm->rx_ntb_len + len);

    if (ncm->rx_block_length == 0 && ncm->rx_ntb_len >= USB_NCM_NTH16_LENGTH) {
        ncm->rx_block_length = read_u16(ncm->rx_ntb + 8);
    }

    if (rx_block_is_complete(ncm, len)) {
        bool padded = rx_transfer_runs_past_block(ncm, len);

        rx_complete_block(ncm, len);

        /* Not a new block: the rest of this one's transfer */
        ncm->rx_discarding = ncm->rx_discarding || padded;
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/* Notifications                                                             */
/* ------------------------------------------------------------------------- */

static void notification_write_header(uint8_t *packet, uint8_t notification, uint16_t value,
                                      uint8_t interface, uint16_t length) {
    packet[0] = USB_REQUEST_DIRECTION_IN | USB_REQUEST_TYPE_CLASS | USB_REQUEST_RECIPIENT_INTERFACE;
    packet[1] = notification;
    write_u16(packet + 2, value);
    write_u16(packet + 4, interface);
    write_u16(packet + 6, length);
}

/* The speed the host displays for the interface. Both directions are the
 * same here: the limit is the shared full-speed bus, not either direction
 * on its own. */
static bool notification_send_speed_change(usb_ncm_t *ncm) {
    uint8_t packet[sizeof(usb_cdc_notification_t) + sizeof(usb_cdc_connection_speed_t)];

    notification_write_header(packet, USB_CDC_NOTIFY_CONNECTION_SPEED_CHANGE, 0, ncm->comm_interface,
                              sizeof(usb_cdc_connection_speed_t));
    write_u32(packet + sizeof(usb_cdc_notification_t), PICO_USB_NCM_LINK_SPEED_BPS);
    write_u32(packet + sizeof(usb_cdc_notification_t) + 4, PICO_USB_NCM_LINK_SPEED_BPS);

    return usb_endpoint_write(ncm->notification_ep, packet, sizeof(packet));
}

static bool notification_send_network_connection(usb_ncm_t *ncm, bool connected) {
    uint8_t packet[sizeof(usb_cdc_notification_t)];

    notification_write_header(packet, USB_CDC_NOTIFY_NETWORK_CONNECTION, connected ? 1 : 0,
                              ncm->comm_interface, 0);

    return usb_endpoint_write(ncm->notification_ep, packet, sizeof(packet));
}

/* Report the speed before the link comes up, so the host knows what it is
 * connecting to, and report the link state whenever it differs from what
 * the host was last told. Driven from the state rather than from a queue of
 * events, so a link that goes up and down faster than the host polls ends
 * up reported correctly rather than as a backlog. */
static void notification_send_pending(usb_ncm_t *ncm) {
    if (ncm->notification_ep == NULL) {
        return;
    }

    /* link_up is set from thread context on either core. One reading is
     * used throughout: were it read again after sending, a change in
     * between would be recorded as told to the host when it was not. */
    bool link_up = ncm->link_up;

    if (link_up && !ncm->speed_sent) {
        ncm->speed_sent = notification_send_speed_change(ncm);
        return;
    }

    if (link_up != ncm->connection_sent) {
        if (!notification_send_network_connection(ncm, link_up)) {
            return;
        }

        ncm->connection_sent = link_up;

        /* A link that comes back up reports its speed again */
        if (!link_up) {
            ncm->speed_sent = false;
        }
    }
}

static void notification_in_ready(usb_endpoint_t *ep, void *context) {
    (void) ep;

    notification_send_pending(context);
}

/* ------------------------------------------------------------------------- */
/* Alternate settings on the data interface                                  */
/* ------------------------------------------------------------------------- */

/* The host halting the bulk OUT endpoint loses the packets of the block
 * part way in, and it will start the next transfer from the beginning, so
 * the partial block goes. Datagrams already parsed out of an earlier block
 * are untouched: the application is still owed those. */
static void rx_halted(usb_endpoint_t *ep, void *context, bool halted) {
    (void) ep;
    usb_ncm_t *ncm = context;

    if (!halted) {
        return;
    }

    ncm->rx_discarding = false;
    rx_start_new_block(ncm);
}

/* A halt empties the endpoint, and with it a notification written but not
 * yet read, which is recorded as told to the host. Once the halt is cleared
 * the host is told the speed and the link again, whichever way the link
 * is: both are statements of current state, and a repeat costs one packet. */
static void notification_halted(usb_endpoint_t *ep, void *context, bool halted) {
    usb_ncm_t *ncm = context;

    if (halted) {
        return;
    }

    ncm->speed_sent = false;
    ncm->connection_sent = !ncm->link_up;
    usb_endpoint_request_service(ep);
}

static const usb_endpoint_handler_t notification_handler = {
    .in_ready = notification_in_ready,
    .halted = notification_halted,
};
static const usb_endpoint_handler_t in_handler = { .in_ready = tx_in_ready, .halted = tx_halted };
static const usb_endpoint_handler_t out_handler = { .out_packet = rx_out_packet, .halted = rx_halted };

static void data_reset_state(usb_ncm_t *ncm) {
    /* Both queues are cleared under the lock their thread-side users hold:
     * usb_ncm_read_frame() across its look, copy and release of a frame
     * (clearing the receive queue moves the reader's index, and makes room
     * for a new block in the buffer it may be copying from), and
     * usb_ncm_write_frame() across its length word and body */
    uint32_t state = usb_lock_enter();
    usb_ring_buffer_clear(&ncm->tx_queue);
    usb_ring_buffer_clear(&ncm->rx_descriptors);
    usb_lock_exit(state);

    ncm->tx_ntb_len = 0;
    ncm->tx_ntb_sent = 0;
    ncm->tx_zero_length_needed = false;

    /* wSequence counts the blocks of one data session, so it starts again
     * when the host brings the interface up (NCM 1.0 section 3.2.1) */
    ncm->tx_sequence = 0;
    ncm->rx_discarding = false;
    rx_start_new_block(ncm);
}

static void data_announce(usb_ncm_t *ncm, bool enabled) {
    if (ncm->callbacks.data_interface_enabled != NULL) {
        ncm->callbacks.data_interface_enabled(ncm, enabled);
    }
}

/* Shut the bulk pair down and forget anything that was in flight through
 * it. The endpoint layer keeps the DPRAM it allocated, so reopening costs
 * nothing (see usb_endpoint_open). */
static void data_endpoints_close(usb_ncm_t *ncm) {
    ncm->data_enabled = false;

    usb_endpoint_close(ncm->in_ep);
    usb_endpoint_close(ncm->out_ep);
    ncm->in_ep = NULL;
    ncm->out_ep = NULL;

    data_reset_state(ncm);
}

static bool data_endpoints_open(usb_ncm_t *ncm) {
    ncm->in_ep = usb_endpoint_open(ncm->in_address, USB_TRANSFER_TYPE_BULK, NCM_BULK_PACKET_SIZE,
                                   &in_handler, ncm);
    ncm->out_ep = usb_endpoint_open(ncm->out_address, USB_TRANSFER_TYPE_BULK, NCM_BULK_PACKET_SIZE,
                                    &out_handler, ncm);

    if (ncm->in_ep == NULL || ncm->out_ep == NULL) {
        usb_endpoint_close(ncm->in_ep);
        usb_endpoint_close(ncm->out_ep);
        ncm->in_ep = NULL;
        ncm->out_ep = NULL;
        return false;
    }

    ncm->tx_buffers_free = usb_endpoint_in_free_buffers(ncm->in_ep);
    ncm->data_enabled = true;

    return true;
}

/* Select an alternate setting on the data interface: 1 opens the bulk pair,
 * 0 leaves no endpoints at all, which is the state a host leaves the
 * interface in while it is not using the network.
 *
 * The endpoints are closed and reopened even when the setting asked for is
 * the one already selected, because SET_INTERFACE resets the data toggle of
 * every endpoint in the interface whether the setting changed or not
 * (USB 2.0 section 9.4.10) and the host will have done so at its end. A
 * device that kept its toggles would then lose the next packet. The
 * callback only fires when the state really changed. */
static bool data_select(usb_ncm_t *ncm, uint8_t alternate) {
    bool was_enabled = ncm->data_enabled;

    data_endpoints_close(ncm);

    if (alternate == 1 && !data_endpoints_open(ncm)) {
        if (was_enabled) {
            data_announce(ncm, false);
        }
        return false;
    }

    if (ncm->data_enabled != was_enabled) {
        data_announce(ncm, ncm->data_enabled);
    }

    /* The host has just selected the data interface, and it does not carry
     * over what it was told about the link beforehand: its driver starts
     * again from "disconnected" and waits to be informed.
     *
     * So what the device believes the host knows is discarded here and
     * reported again, rather than being treated as still true. Without
     * this, disabling and re-enabling the adapter in Windows leaves it
     * showing "network cable unplugged" for good: the link never changed,
     * so nothing looked like it needed saying, while the host sat waiting
     * to be told something the device thought it had already said.
     *
     * Re-reporting unasked is correct for these two notifications in a way
     * it would not be for an event queue. Both are statements of current
     * state - this is the speed, the link is up - so the worst a repeat
     * costs is one 8-byte interrupt packet the host already agreed with.
     * Saying it twice is cheap; not saying it at all is a dead interface. */
    if (alternate == 1) {
        ncm->speed_sent = false;
        ncm->connection_sent = false;

        if (ncm->notification_ep != NULL) {
            usb_endpoint_request_service(ncm->notification_ep);
        }
    }

    return true;
}

/* The configuration is going away, so the interface goes with it */
static void data_shutdown(usb_ncm_t *ncm) {
    bool was_enabled = ncm->data_enabled;

    data_endpoints_close(ncm);

    if (was_enabled) {
        data_announce(ncm, false);
    }
}

/* The core offers interface requests to the owning class driver before its
 * own handling (see handle_interface_request in core/usb_requests.c), which
 * is what lets alternate settings live here rather than in the core: this
 * is the only class in the library that has more than one. */
static bool handle_set_interface(usb_ncm_t *ncm, const usb_setup_packet_t *setup) {
    uint16_t alternate = setup->wValue;

    if (setup->wIndex == ncm->comm_interface) {
        return false;               /* only setting 0; let the core answer */
    }

    if (setup->wIndex != ncm->data_interface || alternate > 1) {
        return false;
    }

    if (!data_select(ncm, (uint8_t) alternate)) {
        /* No DPRAM for the bulk pair. data_select() has already closed
         * them, so the interface is in effect on setting 0 now: say so to
         * GET_INTERFACE rather than repeating a 1 with no endpoints open. */
        ncm->alternate_setting = 0;
        return false;
    }

    ncm->alternate_setting = (uint8_t) alternate;
    usb_control_ack();

    return true;
}

static bool handle_get_interface(usb_ncm_t *ncm, const usb_setup_packet_t *setup) {
    uint8_t alternate;

    if (setup->wIndex != ncm->data_interface) {
        return false;               /* the core's answer of 0 is right */
    }

    alternate = ncm->alternate_setting;
    usb_control_send(&alternate, sizeof(alternate));

    return true;
}

static bool ncm_standard_interface_request(usb_ncm_t *ncm, const usb_setup_packet_t *setup) {
    switch (setup->bRequest) {
        case USB_REQUEST_SET_INTERFACE:
            return handle_set_interface(ncm, setup);

        case USB_REQUEST_GET_INTERFACE:
            return handle_get_interface(ncm, setup);

        default:
            return false;
    }
}

/* ------------------------------------------------------------------------- */
/* Class requests                                                            */
/* ------------------------------------------------------------------------- */

/* The NTB parameter structure (NCM 1.0 table 6-3). The divisor, payload
 * remainder and alignment values describe where datagrams and pointer
 * tables may sit: a 4-byte alignment with no offset, which is the simplest
 * thing both sides can honour and the least a host may ask for. */
static void build_ntb_parameters(uint8_t *out) {
    write_u16(out, USB_NCM_NTB_PARAMETERS_LENGTH);
    write_u16(out + 2, USB_NCM_NTB_FORMAT_16_SUPPORTED);

    write_u32(out + 4, PICO_USB_NCM_NTB_IN_SIZE);
    write_u16(out + 8, USB_NCM_ALIGNMENT);              /* wNdpInDivisor */
    write_u16(out + 10, 0);                             /* wNdpInPayloadRemainder */
    write_u16(out + 12, USB_NCM_ALIGNMENT);             /* wNdpInAlignment */
    write_u16(out + 14, 0);                             /* wReserved */

    write_u32(out + 16, PICO_USB_NCM_NTB_OUT_SIZE);
    write_u16(out + 20, USB_NCM_ALIGNMENT);             /* wNdpOutDivisor */
    write_u16(out + 22, 0);                             /* wNdpOutPayloadRemainder */
    write_u16(out + 24, USB_NCM_ALIGNMENT);             /* wNdpOutAlignment */
    write_u16(out + 26, PICO_USB_NCM_MAX_DATAGRAMS_OUT);/* wNtbOutMaxDatagrams */
}

static bool handle_get_ntb_parameters(void) {
    uint8_t *out = usb_control_get_buffer();

    build_ntb_parameters(out);
    usb_control_send(out, USB_NCM_NTB_PARAMETERS_LENGTH);

    return true;
}

/* The host says which frames it wants forwarded to it (ECM 1.2 table 8).
 * The request is mandatory, so answering it is not optional (NCM 1.0
 * section 6.2), and with PICO_USB_NCM_HOST_PACKET_FILTER the bits are then
 * acted on in usb_ncm_write_frame() rather than only recorded.
 *
 * Acting on them matters for a bridge rather than for throughput. DECnet
 * Phase IV and LAT announce services and exchange routing hellos over
 * multicast, so a device that quietly forwarded everything would be
 * forwarding frames a host driver may discard anyway - and, worse, a device
 * that filtered without being told to would drop them. Hence the pair:
 * nothing is filtered until this request arrives, and after it the
 * host's own word decides. */
static bool handle_set_ethernet_packet_filter(usb_ncm_t *ncm, const usb_setup_packet_t *setup) {
    if (setup->wLength != 0) {
        return false;               /* the filter is wValue; there is no data stage */
    }

    ncm->packet_filter = setup->wValue;
    ncm->packet_filter_set = true;
    usb_control_ack();

    if (ncm->callbacks.packet_filter_changed != NULL) {
        ncm->callbacks.packet_filter_changed(ncm, ncm->packet_filter);
    }

    return true;
}

/* NTB-16 only. Stalling SET_NTB_FORMAT(NTB-32) is the specified way to say
 * so to a host that asks anyway, and bmNtbFormatsSupported has already told
 * it not to. */
static bool handle_set_ntb_format(const usb_setup_packet_t *setup) {
    if (setup->wValue != USB_NCM_NTB_FORMAT_16 || setup->wLength != 0) {
        return false;
    }

    usb_control_ack();

    return true;
}

static bool handle_get_ntb_format(void) {
    uint8_t out[2];

    write_u16(out, USB_NCM_NTB_FORMAT_16);
    usb_control_send(out, sizeof(out));

    return true;
}

static bool handle_get_ntb_input_size(const usb_ncm_t *ncm) {
    uint8_t out[4];

    write_u32(out, ncm->ntb_in_size);
    usb_control_send(out, sizeof(out));

    return true;
}

/* The host may ask for smaller transmitted blocks than the device offered,
 * and is then entitled to get them: the size is remembered and bounds every
 * block built afterwards. A value below the specification floor, or above
 * what the device offered, is refused.
 *
 * The floor of 2048 is also what the static assertion at the top of this
 * file guarantees holds one frame of the full MTU, so no accepted value can
 * leave a frame that can never be sent.
 *
 * Only the four-byte form is accepted: the eight-byte form also sets
 * wNtbInMaxDatagrams, and declaring it would need
 * USB_NCM_CAP_NTB_INPUT_SIZE_8 in bmNetworkCapabilities. */
static bool set_ntb_input_size_received(void *context, const uint8_t *data, uint16_t len) {
    usb_ncm_t *ncm = context;
    uint32_t size;

    if (len < 4) {
        return false;
    }

    size = read_u32(data);

    if (size < USB_NCM_NTB_MIN_SIZE || size > PICO_USB_NCM_NTB_IN_SIZE) {
        return false;
    }

    ncm->ntb_in_size = (uint16_t) size;

    return true;
}

static bool handle_set_ntb_input_size(usb_ncm_t *ncm, const usb_setup_packet_t *setup) {
    if (setup->wLength != 4) {
        return false;
    }

    usb_control_receive(set_ntb_input_size_received, ncm);

    return true;
}

static bool ncm_class_interface_request(usb_ncm_t *ncm, const usb_setup_packet_t *setup) {
    switch (setup->bRequest) {
        case USB_NCM_REQUEST_GET_NTB_PARAMETERS:
            return handle_get_ntb_parameters();

        case USB_NCM_REQUEST_SET_ETHERNET_PACKET_FILTER:
            return handle_set_ethernet_packet_filter(ncm, setup);

        case USB_NCM_REQUEST_GET_NTB_INPUT_SIZE:
            return handle_get_ntb_input_size(ncm);

        case USB_NCM_REQUEST_SET_NTB_INPUT_SIZE:
            return handle_set_ntb_input_size(ncm, setup);

        case USB_NCM_REQUEST_GET_NTB_FORMAT:
            return handle_get_ntb_format();

        case USB_NCM_REQUEST_SET_NTB_FORMAT:
            return handle_set_ntb_format(setup);

        /* Everything else in NCM 1.0 table 6-2 is optional, is not declared
         * in bmNetworkCapabilities, and stalls */
        default:
            return false;
    }
}

static bool ncm_control_request(void *instance, const usb_setup_packet_t *setup) {
    usb_ncm_t *ncm = instance;

    if (usb_setup_recipient(setup) != USB_REQUEST_RECIPIENT_INTERFACE) {
        return false;
    }

    if (setup->wIndex != ncm->comm_interface && setup->wIndex != ncm->data_interface) {
        return false;
    }

    /* Alternate setting switching arrives as a standard request on the data
     * interface; the NCM class requests all arrive on the communication
     * interface */
    if (usb_setup_type(setup) == USB_REQUEST_TYPE_STANDARD) {
        return ncm_standard_interface_request(ncm, setup);
    }

    if (usb_setup_type(setup) != USB_REQUEST_TYPE_CLASS || setup->wIndex != ncm->comm_interface) {
        return false;
    }

    return ncm_class_interface_request(ncm, setup);
}

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

static void ncm_configured(void *instance, bool configured) {
    usb_ncm_t *ncm = instance;

    data_shutdown(ncm);

    ncm->configured = false;
    ncm->detaching = false;
    ncm->alternate_setting = 0;
    ncm->notification_ep = NULL;
    ncm->link_up = false;
    ncm->speed_sent = false;
    ncm->connection_sent = false;
    ncm->packet_filter = 0;
    ncm->packet_filter_set = false;

    /* Anything the host negotiated belonged to the old configuration */
    ncm->ntb_in_size = PICO_USB_NCM_NTB_IN_SIZE;

    if (!configured) {
        return;
    }

    ncm->notification_ep = usb_endpoint_open(ncm->notification_address, USB_TRANSFER_TYPE_INTERRUPT,
                                             NCM_NOTIFICATION_PACKET_SIZE, &notification_handler, ncm);
    ncm->configured = (ncm->notification_ep != NULL);

    if (!ncm->configured) {
        return;
    }

    /* The host is told the link is up as soon as it configures the device,
     * which is what lets it bring the interface up without the application
     * having to do anything. The data interface is still on alternate
     * setting 0 at this point, so no frame moves until the host asks for
     * setting 1. */
    if (ncm->link_requested >= 0 ? ncm->link_requested != 0 : PICO_USB_NCM_LINK_UP_ON_CONFIGURE) {
        /* An application that has set the link itself keeps its choice
         * across re-enumeration, rather than having the default override
         * it - or, with the default off, never seeing its link come up */
        ncm->link_up = true;
        notification_send_pending(ncm);
    }
}

/* ------------------------------------------------------------------------- */
/* Link state                                                                */
/* ------------------------------------------------------------------------- */

/* During an orderly disconnect only "down" is accepted. The second look at
 * detaching catches ncm_detach_begin() on the other core landing between
 * the first look and the store. */
static void link_up_store(usb_ncm_t *ncm, bool up) {
    ncm->link_up = up && !ncm->detaching;
    usb_endpoint_memory_barrier();

    if (ncm->detaching) {
        ncm->link_up = false;
    }
}

/* What the host is told, apart from what the application asked for
 * (link_requested), so that an orderly disconnect can take the link down
 * without changing the state the next configuration starts with */
static void link_report(usb_ncm_t *ncm, bool up) {
    usb_endpoint_t *ep = ncm->notification_ep;   /* read once: the interrupt may clear it */

    link_up_store(ncm, up);

    if (ep == NULL || !ncm->configured) {
        return;
    }

    /* notification_send_pending() works out what the host still needs to be
     * told, from the interrupt */
    usb_endpoint_request_service(ep);
}

/* ------------------------------------------------------------------------- */
/* Orderly disconnect                                                        */
/* ------------------------------------------------------------------------- */

/* Pull the cable: the host takes the carrier down and its network manager
 * deconfigures the interface, instead of losing it mid-session. */
static void ncm_detach_begin(void *instance) {
    usb_ncm_t *ncm = instance;

    ncm->detaching = true;
    usb_endpoint_memory_barrier();
    link_report(ncm, false);
}

/* connection_sent is also false when the host was never told the link was
 * up, or forgot it on reselecting the data interface: nothing to retract */
static bool link_down_delivered(const usb_ncm_t *ncm, usb_endpoint_t *ep) {
    return !ncm->link_up && !ncm->connection_sent && usb_endpoint_in_is_idle(ep);
}

/* Until the host has taken NETWORK_CONNECTION(0), then for up to
 * PICO_USB_NCM_DETACH_LINK_MS while it still has the data interface
 * selected. A host need not deselect it after a link loss, so the dwell
 * is a courtesy, not a handshake. */
static bool ncm_detach_pending(void *instance, uint32_t elapsed_ms) {
    usb_ncm_t *ncm = instance;
    usb_endpoint_t *ep = ncm->notification_ep;   /* read once: the interrupt may clear it */

    if (ep == NULL || !ncm->configured) {
        return false;
    }

    if (!link_down_delivered(ncm, ep)) {
        return true;
    }

    return ncm->data_enabled && elapsed_ms < PICO_USB_NCM_DETACH_LINK_MS;
}

static const usb_class_driver_t ncm_class_driver = {
    .name = "CDC/NCM",
    .interface_count = 2,
    .build_descriptors = ncm_build_descriptors,
    .configured = ncm_configured,
    .control_request = ncm_control_request,
    .detach_begin = ncm_detach_begin,
    .detach_pending = ncm_detach_pending,

    /* Windows 11 binds its in-box UsbNcm.sys from the class codes alone;
     * Windows 10 does not reliably do so and matches this compatible ID
     * instead, which is why core/usb_ms_os.c exists */
    .ms_compatible_id = USB_MS_OS_COMPAT_ID_NCM,
};

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

static void init_tx_queue(usb_ncm_t *ncm) {
    uint8_t *storage = ncm->config.tx_queue_storage;
    uint32_t size = ncm->config.tx_queue_size;

    if (storage == NULL) {
        storage = ncm->tx_queue_default_storage;
        size = sizeof(ncm->tx_queue_default_storage);
    }

    usb_ring_buffer_init(&ncm->tx_queue, storage, size);

    /* As the _Static_assert above does for the default: a smaller queue
     * would refuse a full-size frame for ever */
    if (usb_ring_buffer_capacity(&ncm->tx_queue) < PICO_USB_NCM_MTU + NCM_TX_QUEUE_HEADER) {
        panic("lib_pico_usb: NCM tx_queue_size must hold one frame of PICO_USB_NCM_MTU bytes");
    }
}

void usb_ncm_init(usb_ncm_t *ncm, const usb_ncm_config_t *config) {
    memset(ncm, 0, sizeof(*ncm));

    if (config != NULL) {
        ncm->config = *config;
    }

    ncm->ntb_in_size = PICO_USB_NCM_NTB_IN_SIZE;
    ncm->link_requested = -1;
    usb_lock_init();

    /* Before usb_device_init(), so before the USB interrupt exists. The
     * MAC address is settled here, once, and never looked up again. */
    mac_init(ncm);
    init_tx_queue(ncm);
    usb_ring_buffer_init(&ncm->rx_descriptors, ncm->rx_descriptor_storage,
                         sizeof(ncm->rx_descriptor_storage));

    usb_class_register(&ncm_class_driver, ncm);
}

void usb_ncm_set_callbacks(usb_ncm_t *ncm, const usb_ncm_callbacks_t *callbacks) {
    if (callbacks != NULL) {
        ncm->callbacks = *callbacks;
    } else {
        memset(&ncm->callbacks, 0, sizeof(ncm->callbacks));
    }
}

const uint8_t *usb_ncm_get_mac_address(const usb_ncm_t *ncm) {
    return ncm->mac_address;
}

bool usb_ncm_link_up(const usb_ncm_t *ncm) {
    return ncm->configured && ncm->data_enabled && ncm->link_up;
}

bool usb_ncm_data_enabled(const usb_ncm_t *ncm) {
    return ncm->configured && ncm->data_enabled;
}

void usb_ncm_set_link_up(usb_ncm_t *ncm, bool up) {
    ncm->link_requested = up ? 1 : 0;
    link_report(ncm, up);
}

/* --- receive --- */

uint16_t usb_ncm_peek_frame_length(const usb_ncm_t *ncm) {
    uint16_t index;
    uint16_t length;

    return rx_peek_datagram(ncm, &index, &length) ? length : 0;
}

bool usb_ncm_frame_available(const usb_ncm_t *ncm) {
    return rx_has_pending_datagrams(ncm);
}

/* Once every frame in the block has been read the buffer is free again, so
 * let the endpoint offer the packet it was holding. Like usb_cdc_read()
 * this runs after every read, including one that found nothing: with the
 * application on the other core, the interrupt can mark a packet held just
 * after the previous read looked. */
static void rx_resume_if_held(usb_ncm_t *ncm) {
    usb_endpoint_t *ep = ncm->out_ep;            /* read once: the interrupt may clear it */

    /* The room just made must be visible before out_held is read: the
     * interrupt's second offer relies on the same order from its side */
    usb_endpoint_memory_barrier();

    if (ep != NULL && !rx_has_pending_datagrams(ncm) && usb_endpoint_out_is_held(ep)) {
        usb_endpoint_out_resume(ep);
    }
}

uint16_t usb_ncm_read_frame(usb_ncm_t *ncm, uint8_t *buf, uint16_t max_len) {
    uint16_t index;
    uint16_t length;
    uint16_t copied = 0;
    uint32_t state = usb_lock_enter();      /* see data_reset_state() */

    if (rx_peek_datagram(ncm, &index, &length)) {
        /* Half an Ethernet frame is worse than none, so an undersized
         * buffer discards the frame rather than truncating it. The bound on
         * rx_ntb is checked again here, having been checked when the block
         * was parsed, because this is the copy that would run off the end
         * of it. */
        if (length <= max_len && (uint32_t) index + length <= sizeof(ncm->rx_ntb)) {
            memcpy(buf, ncm->rx_ntb + index, length);
            copied = length;
        }

        /* Releases the space, with the barrier that orders the copy above
         * before the interrupt may reuse the buffer */
        usb_ring_buffer_skip(&ncm->rx_descriptors, USB_NCM_RX_DESCRIPTOR_LENGTH);
    }

    usb_lock_exit(state);
    rx_resume_if_held(ncm);

    return copied;
}

/* --- the host's packet filter --- */

/* All six octets set: the Ethernet broadcast address */
static bool mac_is_broadcast(const uint8_t *mac) {
    for (uint8_t i = 0; i < USB_NCM_MAC_ADDRESS_BYTES; i++) {
        if (mac[i] != 0xFF) {
            return false;
        }
    }

    return true;
}

static bool mac_is_multicast(const uint8_t *mac) {
    return (mac[0] & USB_NCM_MAC_MULTICAST_BIT) != 0;
}

static bool mac_is_ours(const usb_ncm_t *ncm, const uint8_t *mac) {
    return memcmp(mac, ncm->mac_address, USB_NCM_MAC_ADDRESS_BYTES) == 0;
}

/* Which bit of the filter a destination address needs set before this
 * device may forward the frame to the host (ECM 1.2 table 8).
 *
 * PROMISCUOUS passes everything, so it is tested first and separately.
 * Otherwise the four cases are broadcast, multicast, this device's own
 * unicast address, and some other unicast address - the last of which only
 * promiscuous mode can want, since by definition the host is not it.
 *
 * MULTICAST (0x10) means "the addresses in the multicast filter list", and
 * this device declares wNumberMCFilters as 0, so there is no list for the
 * host to have filled in and SET_ETHERNET_MULTICAST_FILTERS is not
 * supported. Read strictly, that makes the bit unsatisfiable and every
 * multicast frame droppable. It is taken here as the host asking for
 * multicast, because the alternative silently drops the routing hellos and
 * service announcements DECnet and LAT depend on, and a host that sets the
 * bit while offering no list cannot mean anything narrower by it. */
bool usb_ncm_destination_passes_filter(const usb_ncm_t *ncm, const uint8_t *destination) {
#if PICO_USB_NCM_HOST_PACKET_FILTER
    uint16_t filter = ncm->packet_filter;

    /* The host has not said, so it gets everything */
    if (!ncm->packet_filter_set) {
        return true;
    }

    if ((filter & USB_NCM_PACKET_FILTER_PROMISCUOUS) != 0) {
        return true;
    }

    if (mac_is_broadcast(destination)) {
        return (filter & USB_NCM_PACKET_FILTER_BROADCAST) != 0;
    }

    if (mac_is_multicast(destination)) {
        return (filter & (USB_NCM_PACKET_FILTER_ALL_MULTICAST
                          | USB_NCM_PACKET_FILTER_MULTICAST)) != 0;
    }

    if (mac_is_ours(ncm, destination)) {
        return (filter & USB_NCM_PACKET_FILTER_DIRECTED) != 0;
    }

    /* A unicast address that is not this device's: only a host in
     * promiscuous mode, handled above, has any use for it */
    return false;
#else
    (void) ncm;
    (void) destination;

    return true;
#endif
}

uint16_t usb_ncm_packet_filter(const usb_ncm_t *ncm) {
    return ncm->packet_filter;
}

/* --- transmit --- */

uint32_t usb_ncm_write_available(const usb_ncm_t *ncm) {
    return usb_ncm_link_up(ncm) ? usb_ring_buffer_free(&ncm->tx_queue) : 0;
}

bool usb_ncm_can_write_frame(const usb_ncm_t *ncm, uint16_t len) {
    if (len == 0 || len > PICO_USB_NCM_MTU) {
        return false;
    }

    return usb_ncm_write_available(ncm) >= (uint32_t) len + NCM_TX_QUEUE_HEADER;
}

bool usb_ncm_write_frame(usb_ncm_t *ncm, const uint8_t *frame, uint16_t len) {
    usb_endpoint_t *ep = ncm->in_ep;             /* read once: the interrupt may clear it */
    uint8_t header[NCM_TX_QUEUE_HEADER];

    if (ep == NULL || !usb_ncm_can_write_frame(ncm, len)) {
        ncm->tx_frames_refused++;
        return false;
    }

    /* The destination address lives in the first six bytes of the frame, so
     * a frame too short to have an Ethernet header cannot be classified;
     * can_write_frame() has already refused a zero-length one, and anything
     * shorter than a header is malformed either way.
     *
     * Dropping here returns true, not false. The frame was accepted and the
     * host has asked not to be sent it, so there is nothing the caller
     * could retry - returning false would have an application retrying for
     * ever, or counting a send failure that is not one. */
    if (len >= USB_NCM_MAC_ADDRESS_BYTES && !usb_ncm_destination_passes_filter(ncm, frame)) {
        ncm->tx_frames_filtered++;
        return true;
    }

    /* The length goes in first and the body second. This side is the only
     * producer, so the space checked for above cannot be taken away, and
     * the interrupt will not take the frame until all of it is there (see
     * tx_peek_frame_length). */
    write_u16(header, (uint16_t) (NCM_TX_QUEUE_TAG | len));

    /* Under the lock, so that the interrupt's clear of the queue on
     * SET_INTERFACE cannot fall between the length word and the body */
    uint32_t state = usb_lock_enter();
    usb_ring_buffer_write(&ncm->tx_queue, header, sizeof(header));
    usb_ring_buffer_write(&ncm->tx_queue, frame, len);
    usb_lock_exit(state);

    /* The interrupt packs it into an NTB; this works from either core */
    usb_endpoint_request_service(ep);

    return true;
}

/* Read in the order a frame moves, queue to block to endpoint, so one on
 * its way is seen at the stage it has reached */
bool usb_ncm_transmit_idle(const usb_ncm_t *ncm) {
    const usb_endpoint_t *ep = ncm->in_ep;      /* read once: the interrupt may clear it */

    if (ep == NULL) {
        return true;
    }

    return usb_ring_buffer_is_empty(&ncm->tx_queue)
           && ncm->tx_ntb_len == 0
           && !ncm->tx_zero_length_needed
           && usb_endpoint_in_is_idle(ep);
}

uint32_t usb_ncm_packets_taken(const usb_ncm_t *ncm) {
    return ncm->tx_packets_taken;
}

/* --- counters --- */

uint32_t usb_ncm_frames_received(const usb_ncm_t *ncm) {
    return ncm->frames_received;
}

uint32_t usb_ncm_frames_sent(const usb_ncm_t *ncm) {
    return ncm->frames_sent;
}

uint32_t usb_ncm_frames_filtered(const usb_ncm_t *ncm) {
    return ncm->tx_frames_filtered;
}

uint32_t usb_ncm_blocks_rejected(const usb_ncm_t *ncm) {
    return ncm->rx_blocks_rejected;
}
