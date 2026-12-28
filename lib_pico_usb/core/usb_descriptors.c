/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Builds the device, configuration and string descriptors from the device
 * configuration and the registered class instances. Done once, at
 * usb_device_init(), into static buffers.
 */

#include <string.h>

#include "usb_internal.h"

#if defined(PICO_USB_HOST_TEST)
#define PICO_UNIQUE_BOARD_ID_SIZE_BYTES 8
#else
#include "pico/unique_id.h"
#endif

/* bLength is one byte: 2 + 2 per character */
_Static_assert(PICO_USB_MAX_STRING_CHARS >= 1 && PICO_USB_MAX_STRING_CHARS <= 126,
               "PICO_USB_MAX_STRING_CHARS must be 1 to 126");

static struct {
    usb_device_descriptor_t device;
    uint8_t configuration[PICO_USB_CONFIG_DESCRIPTOR_MAX];
    uint16_t configuration_len;
    const char *strings[PICO_USB_MAX_STRINGS];      /* index 0 is the LANGID slot */
    uint8_t string_count;
    bool strings_refused;                           /* PICO_USB_MAX_STRINGS was too small */
    uint8_t manufacturer_index;
    uint8_t product_index;
    uint8_t serial_index;
    char serial_number[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    uint8_t string_buffer[2 + 2 * PICO_USB_MAX_STRING_CHARS];
} descriptors;

/* ------------------------------------------------------------------------- */
/* Strings                                                                   */
/* ------------------------------------------------------------------------- */

uint8_t usb_descriptor_add_string(const char *text) {
    if (text == NULL) {
        return 0;
    }

    /* Index 0 in a descriptor means "no string", which a host accepts for
     * a name but not for one it needs (NCM's iMACAddress): remembered, and
     * usb_device_init() stops on it */
    if (descriptors.string_count >= PICO_USB_MAX_STRINGS) {
        descriptors.strings_refused = true;
        return 0;
    }

    descriptors.strings[descriptors.string_count] = text;

    return descriptors.string_count++;
}

static void build_serial_number(void) {
#if defined(PICO_USB_HOST_TEST)
    strcpy(descriptors.serial_number, "TEST0000");
#else
    pico_get_unique_board_id_string(descriptors.serial_number, sizeof(descriptors.serial_number));
#endif
}

static const uint8_t *build_langid_descriptor(uint16_t *len) {
    uint8_t *out = descriptors.string_buffer;

    out[0] = 4;
    out[1] = USB_DESCRIPTOR_TYPE_STRING;
    out[2] = (uint8_t) (USB_LANGID_ENGLISH_US & 0xFF);
    out[3] = (uint8_t) (USB_LANGID_ENGLISH_US >> 8);
    *len = 4;

    return out;
}

/* ASCII to UTF-16LE string descriptor */
static const uint8_t *build_string_descriptor(const char *text, uint16_t *len) {
    uint8_t *out = descriptors.string_buffer;
    uint16_t chars = 0;

    while (text[chars] != '\0' && chars < PICO_USB_MAX_STRING_CHARS) {
        out[2 + 2 * chars] = (uint8_t) text[chars];
        out[3 + 2 * chars] = 0;
        chars++;
    }

    out[0] = (uint8_t) (2 + 2 * chars);
    out[1] = USB_DESCRIPTOR_TYPE_STRING;
    *len = out[0];

    return out;
}

const uint8_t *usb_descriptors_get_string(uint8_t index, uint16_t *len) {
    if (index == 0) {
        return build_langid_descriptor(len);
    }

    if (index >= descriptors.string_count) {
        return NULL;
    }

    return build_string_descriptor(descriptors.strings[index], len);
}

/* ------------------------------------------------------------------------- */
/* Descriptor writers for class drivers                                      */
/* ------------------------------------------------------------------------- */

uint16_t usb_descriptor_write_interface(uint8_t *buf, uint8_t number, uint8_t alternate, uint8_t num_endpoints,
                                        uint8_t class_code, uint8_t subclass, uint8_t protocol, uint8_t string_index) {
    usb_interface_descriptor_t desc = {
        .bLength = sizeof(desc),
        .bDescriptorType = USB_DESCRIPTOR_TYPE_INTERFACE,
        .bInterfaceNumber = number,
        .bAlternateSetting = alternate,
        .bNumEndpoints = num_endpoints,
        .bInterfaceClass = class_code,
        .bInterfaceSubClass = subclass,
        .bInterfaceProtocol = protocol,
        .iInterface = string_index,
    };

    memcpy(buf, &desc, sizeof(desc));

    return sizeof(desc);
}

uint16_t usb_descriptor_write_endpoint(uint8_t *buf, uint8_t address, uint8_t transfer_type,
                                       uint16_t max_packet_size, uint8_t interval) {
    usb_endpoint_descriptor_t desc = {
        .bLength = sizeof(desc),
        .bDescriptorType = USB_DESCRIPTOR_TYPE_ENDPOINT,
        .bEndpointAddress = address,
        .bmAttributes = transfer_type,
        .wMaxPacketSize = max_packet_size,
        .bInterval = interval,
    };

    memcpy(buf, &desc, sizeof(desc));

    return sizeof(desc);
}

uint16_t usb_descriptor_write_interface_association(uint8_t *buf, uint8_t first_interface, uint8_t interface_count,
                                                    uint8_t class_code, uint8_t subclass, uint8_t protocol,
                                                    uint8_t string_index) {
    usb_interface_association_descriptor_t desc = {
        .bLength = sizeof(desc),
        .bDescriptorType = USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION,
        .bFirstInterface = first_interface,
        .bInterfaceCount = interface_count,
        .bFunctionClass = class_code,
        .bFunctionSubClass = subclass,
        .bFunctionProtocol = protocol,
        .iFunction = string_index,
    };

    memcpy(buf, &desc, sizeof(desc));

    return sizeof(desc);
}

/* ------------------------------------------------------------------------- */
/* Device and configuration                                                  */
/* ------------------------------------------------------------------------- */

/* With interface association descriptors (which the CDC driver always
 * emits) the device descriptor must announce the "multi-interface
 * function" class so that Windows looks for them */
static bool configuration_uses_associations(void) {
    const uint8_t *p = descriptors.configuration + sizeof(usb_configuration_descriptor_t);
    const uint8_t *end = descriptors.configuration + descriptors.configuration_len;

    while (p + 2 <= end && p[0] != 0) {
        if (p[1] == USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION) {
            return true;
        }
        p += p[0];
    }

    return false;
}

/* Registered before the class strings so that the device strings take the
 * conventional indices 1, 2 and 3 */
static void register_device_strings(void) {
    const usb_device_config_t *config = &usb_device.config;

    descriptors.manufacturer_index = usb_descriptor_add_string(config->manufacturer);
    descriptors.product_index = usb_descriptor_add_string(config->product);
    descriptors.serial_index = usb_descriptor_add_string(config->serial_number != NULL ? config->serial_number
                                                                                       : descriptors.serial_number);
}

static void build_device_descriptor(void) {
    const usb_device_config_t *config = &usb_device.config;
    usb_device_descriptor_t *desc = &descriptors.device;
    bool associations = configuration_uses_associations();

    memset(desc, 0, sizeof(*desc));
    desc->bLength = sizeof(*desc);
    desc->bDescriptorType = USB_DESCRIPTOR_TYPE_DEVICE;
    desc->bcdUSB = PICO_USB_BCD_USB;
    desc->bDeviceClass = associations ? USB_CLASS_MISC : USB_CLASS_PER_INTERFACE;
    desc->bDeviceSubClass = associations ? USB_MISC_SUBCLASS_COMMON : 0;
    desc->bDeviceProtocol = associations ? USB_MISC_PROTOCOL_IAD : 0;
    desc->bMaxPacketSize0 = USB_HW_EP0_MAX_PACKET;
    desc->idVendor = config->vendor_id;
    desc->idProduct = config->product_id;
    desc->bcdDevice = config->device_version;
    desc->iManufacturer = descriptors.manufacturer_index;
    desc->iProduct = descriptors.product_index;
    desc->iSerialNumber = descriptors.serial_index;
    desc->bNumConfigurations = 1;
}

static uint8_t configuration_attributes(void) {
    const usb_device_config_t *config = &usb_device.config;
    uint8_t attributes = USB_CONFIG_ATTRIBUTE_RESERVED_SET;

    if (config->self_powered) {
        attributes |= USB_CONFIG_ATTRIBUTE_SELF_POWERED;
    }

    if (config->remote_wakeup) {
        attributes |= USB_CONFIG_ATTRIBUTE_REMOTE_WAKEUP;
    }

    return attributes;
}

static bool build_configuration_descriptor(void) {
    uint8_t *buf = descriptors.configuration;
    uint16_t offset = sizeof(usb_configuration_descriptor_t);
    uint8_t interface = 0;
    usb_configuration_descriptor_t header;

    usb_device.next_endpoint_number = 1;
    memset(usb_device.interface_owner, 0xFF, sizeof(usb_device.interface_owner));

    for (uint8_t i = 0; i < usb_device.class_count; i++) {
        usb_class_instance_t *instance = &usb_device.classes[i];
        uint16_t written;

        if (interface + instance->driver->interface_count > PICO_USB_MAX_INTERFACES) {
            return false;
        }

        instance->first_interface = interface;
        written = instance->driver->build_descriptors(instance->instance, buf + offset,
                                                      (uint16_t) (sizeof(descriptors.configuration) - offset),
                                                      interface);
        if (written == 0) {
            return false;
        }

        for (uint8_t n = 0; n < instance->driver->interface_count; n++) {
            usb_device.interface_owner[interface + n] = i;
        }

        interface = (uint8_t) (interface + instance->driver->interface_count);
        offset = (uint16_t) (offset + written);
    }

    header.bLength = sizeof(header);
    header.bDescriptorType = USB_DESCRIPTOR_TYPE_CONFIGURATION;
    header.wTotalLength = offset;
    header.bNumInterfaces = interface;
    header.bConfigurationValue = 1;
    header.iConfiguration = 0;
    header.bmAttributes = configuration_attributes();
    header.bMaxPower = (uint8_t) ((usb_device.config.max_power_ma > 500 ? 500 : usb_device.config.max_power_ma) / 2);

    memcpy(buf, &header, sizeof(header));
    descriptors.configuration_len = offset;
    usb_device.interface_count = interface;

    return true;
}

bool usb_descriptors_build(void) {
    memset(&descriptors, 0, sizeof(descriptors));
    descriptors.string_count = 1;           /* index 0 is reserved for the LANGID list */

    build_serial_number();
    register_device_strings();

    if (!build_configuration_descriptor()) {
        return false;
    }

    build_device_descriptor();

    /* Last: the compatible ID sections carry interface numbers, which the
     * configuration descriptor pass has only just assigned */
    usb_ms_os_build();

    return true;
}

bool usb_descriptors_strings_fitted(void) {
    return !descriptors.strings_refused;
}

const uint8_t *usb_descriptors_get_device(uint16_t *len) {
    *len = sizeof(descriptors.device);
    return (const uint8_t *) &descriptors.device;
}

const uint8_t *usb_descriptors_get_configuration(uint16_t *len) {
    *len = descriptors.configuration_len;
    return descriptors.configuration;
}
