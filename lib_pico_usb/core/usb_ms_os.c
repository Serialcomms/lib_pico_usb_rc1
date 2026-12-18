/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Microsoft OS descriptors, version 1.0.
 *
 * Windows matches a driver to a function from its class, subclass and
 * protocol codes. Where that is not enough these descriptors let the device
 * name a "compatible ID" that Windows looks up instead, so that no INF file
 * is needed on the host. The case this was added for is CDC/NCM: Windows 11
 * binds its in-box UsbNcm.sys from the class codes alone, but Windows 10
 * does not reliably do so, and answers to the compatible ID "WINNCM".
 *
 * It works in two steps. The host asks for the string descriptor at index
 * 0xEE, and a device that replies with the "MSFT100" signature is also
 * telling the host which vendor request code to use. The host then sends
 * that vendor request with wIndex 0x0004 and receives the extended
 * compatible ID descriptor: a 16-byte header followed by one 24-byte
 * section for each function that declared an ID.
 *
 * The same mechanism carries a second descriptor at wIndex 0x0005, the
 * extended properties descriptor, which names registry values for Windows
 * to write into the device's own hardware key. This module offers one of
 * them, FriendlyName, when usb_device_config_t.ms_friendly_name is set -
 * which no example does, and which does not do what it was added for.
 *
 * It was added to rename the device in Device Manager without an INF file,
 * the alternative being a signed one: unsigned will not install on 64-bit
 * Windows at all, and signing it so that it outranks the in-box driver
 * needs attestation signing, an EV certificate and a vendor id of one's
 * own. Measured on Windows 10, that does not work, and the reason is
 * structural rather than a matter of getting the descriptor right. Windows
 * asks for it and writes the value, but into the Device Parameters subkey
 * rather than the instance key root, and only the root FriendlyName is a
 * display name. See the field's own comment in usb_device.h and
 * docs/HOST_WINDOWS.md section 6, which has the registry dump.
 *
 * The code stays because the descriptor itself is correct and is the
 * mechanism for properties a driver genuinely reads from Device
 * Parameters - DeviceInterfaceGUIDs being the usual one - and because a
 * tested implementation is a better record of the dead end than a comment
 * describing one.
 *
 * Unlike the compatible ID descriptor, which is addressed to the device,
 * this one is addressed to an interface, with the interface number in
 * wValue rather than wIndex. Both forms are answered here: WinUSB forces
 * wIndex on an interface request, so a device that answers only one form is
 * awkward to verify with host-side tools.
 *
 * Version 1.0 rather than 2.0 deliberately. Version 2.0 is carried in a
 * binary object store, which requires bcdUSB 0x0201 and a BOS descriptor
 * this device does not otherwise need, and 1.0 is what the Linux NCM gadget
 * uses for the same purpose.
 *
 * One host-side caveat worth knowing when testing: Windows caches the
 * outcome of the 0xEE request against the vendor and product ID. A device
 * that stalled it once may never be asked again until the cached entry is
 * removed or the product ID is changed.
 */

#include <string.h>

#include "usb_internal.h"
#include "usb_ms_os.h"

#if PICO_USB_MS_OS_DESCRIPTORS

#define MS_OS_COMPAT_MAX_LENGTH     (USB_MS_OS_COMPAT_HEADER_LENGTH + \
                                     USB_MS_OS_COMPAT_FUNCTION_LENGTH * PICO_USB_MAX_CLASS_INSTANCES)

/* "FriendlyName" as NUL-terminated UTF-16LE: sizeof() counts the C
 * terminator, which is the one the UTF-16 string needs too */
#define MS_OS_PROPERTY_NAME_CHARS   (sizeof(USB_MS_OS_PROPERTY_FRIENDLY_NAME) - 1)
#define MS_OS_PROPERTY_NAME_BYTES   (2 * sizeof(USB_MS_OS_PROPERTY_FRIENDLY_NAME))

/* One property section, with the longest name the configuration allows */
#define MS_OS_PROPERTIES_MAX_LENGTH (USB_MS_OS_PROPERTIES_HEADER_LENGTH + \
                                     USB_MS_OS_PROPERTIES_SECTION_OVERHEAD + \
                                     MS_OS_PROPERTY_NAME_BYTES + \
                                     2 * (PICO_USB_MS_OS_FRIENDLY_NAME_MAX + 1))

static struct {
    uint8_t string[USB_MS_OS_STRING_LENGTH];
    uint8_t compat[MS_OS_COMPAT_MAX_LENGTH];
    uint16_t compat_len;

    uint8_t properties[MS_OS_PROPERTIES_MAX_LENGTH];
    uint16_t properties_len;
    uint8_t properties_interface;   /* the function the name is attached to */

    usb_ms_os_stats_t stats;
} ms_os;

void usb_ms_os_get_stats(usb_ms_os_stats_t *stats) {
    *stats = ms_os.stats;
    stats->available = ms_os.compat_len != 0;
    stats->properties_available = ms_os.properties_len != 0;
    stats->properties_interface = ms_os.properties_interface;
}

/* ------------------------------------------------------------------------- */
/* Building                                                                  */
/* ------------------------------------------------------------------------- */

static void write_le16(uint8_t *out, uint16_t value) {
    out[0] = (uint8_t) (value & 0xFF);
    out[1] = (uint8_t) ((value >> 8) & 0xFF);
}

static void write_le32(uint8_t *out, uint32_t value) {
    out[0] = (uint8_t) (value & 0xFF);
    out[1] = (uint8_t) ((value >> 8) & 0xFF);
    out[2] = (uint8_t) ((value >> 16) & 0xFF);
    out[3] = (uint8_t) ((value >> 24) & 0xFF);
}

/* Functions that named a compatible ID; the others get no section */
static uint8_t count_declared_functions(void) {
    uint8_t count = 0;

    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        if (usb_device.classes[i].driver->ms_compatible_id != NULL) {
            count++;
        }
    }

    return count;
}

/* bLength, bDescriptorType, "MSFT100" in UTF-16LE, the vendor request code
 * the host should use, and one pad byte */
static void build_string(void) {
    static const char signature[] = USB_MS_OS_SIGNATURE;
    uint8_t *out = ms_os.string;

    memset(out, 0, sizeof(ms_os.string));
    out[0] = USB_MS_OS_STRING_LENGTH;
    out[1] = USB_DESCRIPTOR_TYPE_STRING;

    for (uint8_t i = 0; i < USB_MS_OS_SIGNATURE_CHARS; i++) {
        out[2 + 2 * i] = (uint8_t) signature[i];
    }

    out[2 + 2 * USB_MS_OS_SIGNATURE_CHARS] = PICO_USB_MS_OS_VENDOR_CODE;
}

/* Fixed-width, space-free, zero-padded; anything longer is truncated */
static void write_compatible_id(uint8_t *out, const char *text) {
    memset(out, 0, USB_MS_OS_COMPAT_ID_CHARS);

    if (text == NULL) {
        return;
    }

    for (uint8_t i = 0; i < USB_MS_OS_COMPAT_ID_CHARS && text[i] != '\0'; i++) {
        out[i] = (uint8_t) text[i];
    }
}

static void write_compat_header(uint8_t *out, uint8_t count) {
    uint32_t length = USB_MS_OS_COMPAT_HEADER_LENGTH +
                      (uint32_t) USB_MS_OS_COMPAT_FUNCTION_LENGTH * count;

    memset(out, 0, USB_MS_OS_COMPAT_HEADER_LENGTH);
    out[0] = (uint8_t) (length & 0xFF);
    out[1] = (uint8_t) ((length >> 8) & 0xFF);
    out[2] = (uint8_t) ((length >> 16) & 0xFF);
    out[3] = (uint8_t) ((length >> 24) & 0xFF);
    out[4] = (uint8_t) (USB_MS_OS_BCD_VERSION & 0xFF);
    out[5] = (uint8_t) (USB_MS_OS_BCD_VERSION >> 8);
    out[6] = (uint8_t) (USB_MS_OS_INDEX_EXTENDED_COMPAT_ID & 0xFF);
    out[7] = (uint8_t) (USB_MS_OS_INDEX_EXTENDED_COMPAT_ID >> 8);
    out[8] = count;
}

static void write_compat_function(uint8_t *out, const usb_class_instance_t *instance) {
    memset(out, 0, USB_MS_OS_COMPAT_FUNCTION_LENGTH);
    out[0] = instance->first_interface;
    out[1] = USB_MS_OS_COMPAT_FUNCTION_RESERVED;

    write_compatible_id(out + 2, instance->driver->ms_compatible_id);
    write_compatible_id(out + 2 + USB_MS_OS_COMPAT_ID_CHARS, instance->driver->ms_subcompatible_id);
}

/* Plain ASCII widened to UTF-16LE with its terminator, truncated at
 * max_chars. Returns the bytes written, which is what both of the
 * descriptor's length fields count. */
static uint16_t write_utf16(uint8_t *out, const char *text, uint16_t max_chars) {
    uint16_t written = 0;

    for (uint16_t i = 0; i < max_chars && text[i] != '\0'; i++) {
        out[written++] = (uint8_t) text[i];
        out[written++] = 0;
    }

    out[written++] = 0;
    out[written++] = 0;

    return written;
}

/* One REG_SZ property. Returns the section's size, which its own first
 * field also carries. */
static uint16_t write_property_section(uint8_t *out, const char *name, const char *value) {
    uint16_t name_bytes;
    uint16_t value_bytes;
    uint16_t size;

    write_le32(out + USB_MS_OS_PROPERTY_OFFSET_TYPE, USB_MS_OS_PROPERTY_TYPE_SZ);

    name_bytes = write_utf16(out + USB_MS_OS_PROPERTY_OFFSET_NAME, name, MS_OS_PROPERTY_NAME_CHARS);
    write_le16(out + USB_MS_OS_PROPERTY_OFFSET_NAME_LENGTH, name_bytes);

    /* The value's own length field sits between the two strings */
    value_bytes = write_utf16(out + USB_MS_OS_PROPERTY_OFFSET_NAME + name_bytes + 4, value,
                              PICO_USB_MS_OS_FRIENDLY_NAME_MAX);
    write_le32(out + USB_MS_OS_PROPERTY_OFFSET_NAME + name_bytes, value_bytes);

    size = (uint16_t) (USB_MS_OS_PROPERTIES_SECTION_OVERHEAD + name_bytes + value_bytes);
    write_le32(out + USB_MS_OS_PROPERTY_OFFSET_SIZE, size);

    return size;
}

static void write_properties_header(uint8_t *out, uint16_t total, uint16_t count) {
    write_le32(out, total);
    write_le16(out + 4, USB_MS_OS_BCD_VERSION);
    write_le16(out + 6, USB_MS_OS_INDEX_EXTENDED_PROPERTIES);
    write_le16(out + 8, count);
}

/* The name goes to the first function that declared a compatible ID. That
 * is the function Windows binds a driver to, and so the one whose hardware
 * key the property belongs in; a second such function would need its own
 * name and is not something this device has. */
static uint8_t first_declared_interface(void) {
    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        if (usb_device.classes[i].driver->ms_compatible_id != NULL) {
            return usb_device.classes[i].first_interface;
        }
    }

    return 0;
}

static void build_properties(const char *name) {
    uint16_t size;

    if (name == NULL || name[0] == '\0') {
        return;
    }

    size = write_property_section(ms_os.properties + USB_MS_OS_PROPERTIES_HEADER_LENGTH,
                                  USB_MS_OS_PROPERTY_FRIENDLY_NAME, name);
    size = (uint16_t) (size + USB_MS_OS_PROPERTIES_HEADER_LENGTH);

    write_properties_header(ms_os.properties, size, 1);

    ms_os.properties_interface = first_declared_interface();
    ms_os.properties_len = size;
}

/* Called after the configuration descriptor is built, so that every class
 * instance has been given its first interface number */
void usb_ms_os_build(void) {
    uint8_t count = count_declared_functions();
    uint16_t offset = USB_MS_OS_COMPAT_HEADER_LENGTH;

    memset(&ms_os, 0, sizeof(ms_os));

    if (count == 0) {
        return;
    }

    write_compat_header(ms_os.compat, count);

    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];

        if (instance->driver->ms_compatible_id == NULL) {
            continue;
        }

        write_compat_function(ms_os.compat + offset, instance);
        offset = (uint16_t) (offset + USB_MS_OS_COMPAT_FUNCTION_LENGTH);
    }

    build_string();
    ms_os.compat_len = offset;

    build_properties(usb_device.config.ms_friendly_name);
}

/* ------------------------------------------------------------------------- */
/* Requests                                                                  */
/* ------------------------------------------------------------------------- */

/* NULL when no function declared a compatible ID, so that the string is
 * stalled rather than inviting a vendor request with nothing to answer it */
const uint8_t *usb_ms_os_get_string(uint16_t *len) {
    ms_os.stats.signature_requests++;

    if (ms_os.compat_len == 0) {
        ms_os.stats.signature_stalls++;

        return NULL;
    }

    *len = USB_MS_OS_STRING_LENGTH;

    return ms_os.string;
}

/* Every vendor request reaches this module first, whatever its code or
 * recipient, interface ones included. Each that is not an MS OS request it
 * can answer is recorded, so that a host asking with a code or index we do
 * not expect looks different from a host that never asked at all; a class
 * driver may still accept the request afterwards. */
static bool decline_vendor_request(const usb_setup_packet_t *setup) {
    ms_os.stats.vendor_requests_declined++;
    ms_os.stats.last_declined_request = setup->bRequest;
    ms_os.stats.last_declined_index = setup->wIndex;
    ms_os.stats.last_declined_length = setup->wLength;

    return false;
}

static uint16_t bytes_to_send(const usb_setup_packet_t *setup, uint16_t available) {
    return setup->wLength < available ? setup->wLength : available;
}

/* Addressed to the device, per the specification */
static bool send_compat_id(const usb_setup_packet_t *setup) {
    if (usb_setup_recipient(setup) != USB_REQUEST_RECIPIENT_DEVICE) {
        return decline_vendor_request(setup);
    }

    ms_os.stats.compat_id_requests++;
    ms_os.stats.compat_id_bytes_sent = bytes_to_send(setup, ms_os.compat_len);

    usb_control_send(ms_os.compat, ms_os.compat_len);

    return true;
}

/* Addressed to an interface, with the interface number in wValue rather
 * than wIndex. A device-addressed request is answered with the same bytes:
 * there is only one property set here, and answering both forms is what
 * makes the descriptor reachable from host-side tools. */
static bool send_properties(const usb_setup_packet_t *setup) {
    uint8_t recipient = usb_setup_recipient(setup);

    if (ms_os.properties_len == 0) {
        return decline_vendor_request(setup);
    }

    if (recipient == USB_REQUEST_RECIPIENT_INTERFACE) {
        if ((setup->wValue & 0xFF) != ms_os.properties_interface) {
            return decline_vendor_request(setup);
        }
    } else if (recipient != USB_REQUEST_RECIPIENT_DEVICE) {
        return decline_vendor_request(setup);
    }

    ms_os.stats.properties_requests++;
    ms_os.stats.properties_bytes_sent = bytes_to_send(setup, ms_os.properties_len);
    ms_os.stats.last_properties_interface = (uint8_t) (setup->wValue & 0xFF);

    usb_control_send(ms_os.properties, ms_os.properties_len);

    return true;
}

bool usb_ms_os_handle_vendor_request(const usb_setup_packet_t *setup) {
    if (setup->bRequest != PICO_USB_MS_OS_VENDOR_CODE || ms_os.compat_len == 0) {
        return decline_vendor_request(setup);
    }

    if (!usb_setup_is_in(setup)) {
        return decline_vendor_request(setup);
    }

    if (setup->wIndex == USB_MS_OS_INDEX_EXTENDED_COMPAT_ID) {
        return send_compat_id(setup);
    }

    if (setup->wIndex == USB_MS_OS_INDEX_EXTENDED_PROPERTIES) {
        return send_properties(setup);
    }

    return decline_vendor_request(setup);
}

#else  /* PICO_USB_MS_OS_DESCRIPTORS */

void usb_ms_os_build(void) {
}

const uint8_t *usb_ms_os_get_string(uint16_t *len) {
    (void) len;

    return NULL;
}

bool usb_ms_os_handle_vendor_request(const usb_setup_packet_t *setup) {
    (void) setup;

    return false;
}

void usb_ms_os_get_stats(usb_ms_os_stats_t *stats) {
    memset(stats, 0, sizeof(*stats));
}

#endif /* PICO_USB_MS_OS_DESCRIPTORS */
