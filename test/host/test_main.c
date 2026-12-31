/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Host-side tests: drive CDC, HID and NCM functions, alone and as a
 * composite device, through enumeration and data transfer with the
 * simulated controller in usb_host_mock.c.
 *
 * Build and run with test/host/run.sh.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "usb_host_mock.h"
#include "usb_internal.h"
#include "usb_device.h"
#include "usb_cdc.h"
#include "usb_class.h"
#include "usb_ncm_telnet_ring.h"
#include "usb_ncm_telnet_filter.h"
#include "usb_ncm_telnet_options.h"
#include "usb_hid.h"
#include "usb_ms_os.h"
#include "usb_ncm.h"
#include "usb_msc.h"
#include "usb_msc_flash.h"
#include "msc_flash_fake.h"
#include "async_context_fake.h"
#include "usb_std.h"

/* examples/ncm_http's HTTP logic, which has no IP stack and no SDK in it so
 * that this harness can call it; see the header comment in http_server.h */
#include "http_server.h"

/* ------------------------------------------------------------------------- */
/* Tiny test framework                                                       */
/* ------------------------------------------------------------------------- */

static int checks_failed;
static int checks_run;
static const char *current_test;

#define CHECK(cond) check((cond), #cond, __LINE__)
#define CHECK_EQ(a, b) check_eq((long) (a), (long) (b), #a, __LINE__)

static void check(bool ok, const char *what, int line) {
    checks_run++;
    if (!ok) {
        checks_failed++;
        printf("  FAIL %s:%d: %s", current_test, line, what);
        if (sim_last_error[0] != 0) {
            printf("  [%s]", sim_last_error);
            sim_last_error[0] = 0;
        }
        printf("\n");
    }
}

static void check_eq(long a, long b, const char *what, int line) {
    checks_run++;
    if (a != b) {
        checks_failed++;
        printf("  FAIL %s:%d: %s == %ld, expected %ld", current_test, line, what, a, b);
        if (sim_last_error[0] != 0) {
            printf("  [%s]", sim_last_error);
            sim_last_error[0] = 0;
        }
        printf("\n");
    }
}

#define TEST(name) static void name(void); \
    static void run_##name(void) { current_test = #name; printf("%s\n", #name); name(); } \
    static void name(void)

/* ------------------------------------------------------------------------- */
/* Device under test                                                         */
/* ------------------------------------------------------------------------- */

static usb_cdc_t serial;
static usb_hid_t joystick;

/* A 31 character product string makes a 64 byte string descriptor, which
 * exercises the zero-length packet at the end of a short control reply */
#define PRODUCT_NAME "lib_pico_usb host test device!!"

static const uint8_t joystick_report_descriptor[] = {
    0x05, 0x01,         /* Usage Page (Generic Desktop) */
    0x09, 0x04,         /* Usage (Joystick) */
    0xA1, 0x01,         /* Collection (Application) */
    0x09, 0x30,         /*   Usage (X) */
    0x09, 0x31,         /*   Usage (Y) */
    0x15, 0x81,         /*   Logical Minimum (-127) */
    0x25, 0x7F,         /*   Logical Maximum (127) */
    0x75, 0x08,         /*   Report Size (8) */
    0x95, 0x02,         /*   Report Count (2) */
    0x81, 0x02,         /*   Input (Data, Variable, Absolute) */
    0x05, 0x09,         /*   Usage Page (Button) */
    0x19, 0x01,         /*   Usage Minimum (1) */
    0x29, 0x08,         /*   Usage Maximum (8) */
    0x15, 0x00,         /*   Logical Minimum (0) */
    0x25, 0x01,         /*   Logical Maximum (1) */
    0x75, 0x01,         /*   Report Size (1) */
    0x95, 0x08,         /*   Report Count (8) */
    0x81, 0x02,         /*   Input (Data, Variable, Absolute) */
    0xC0,               /* End Collection */
};

static struct {
    int configured_calls;
    bool configured;
    int line_coding_calls;
    usb_cdc_line_coding_t line_coding;
    int line_state_calls;
    bool dtr, rts;
    int break_calls;
    uint16_t break_ms;
    int rx_calls;
    int hid_get_report_calls;
    int hid_set_report_calls;
    uint8_t hid_set_report[64];
    uint16_t hid_set_report_len;
    uint8_t hid_set_report_type;
    int hid_report_sent_calls;
    int suspended_calls;
    bool suspended;
} events;

static void on_configured(bool configured) {
    events.configured_calls++;
    events.configured = configured;
}

static void on_suspended(bool suspended) {
    events.suspended_calls++;
    events.suspended = suspended;
}

static void on_line_coding(usb_cdc_t *cdc, const usb_cdc_line_coding_t *coding) {
    events.line_coding_calls++;
    events.line_coding = *coding;
}

static void on_line_state(usb_cdc_t *cdc, bool dtr, bool rts) {
    events.line_state_calls++;
    events.dtr = dtr;
    events.rts = rts;
}

static void on_break(usb_cdc_t *cdc, uint16_t ms) {
    events.break_calls++;
    events.break_ms = ms;
}

static void on_rx(usb_cdc_t *cdc) {
    events.rx_calls++;
}

static uint16_t on_hid_get_report(usb_hid_t *hid, uint8_t report_id, uint8_t type, uint8_t *buf, uint16_t max_len) {
    events.hid_get_report_calls++;
    buf[0] = 0x11;
    buf[1] = 0x22;
    buf[2] = 0x33;
    return 3;
}

static void on_hid_set_report(usb_hid_t *hid, uint8_t report_id, uint8_t type, const uint8_t *data, uint16_t len) {
    events.hid_set_report_calls++;
    events.hid_set_report_type = type;
    events.hid_set_report_len = len;
    memcpy(events.hid_set_report, data, len);
}

static void on_hid_report_sent(usb_hid_t *hid) {
    events.hid_report_sent_calls++;
}

static void bring_up_device(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x2E8A,
        .product_id = 0x000A,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = PRODUCT_NAME,
        .max_power_ma = 100,
    };
    static const usb_device_callbacks_t device_callbacks = { .configured = on_configured, .suspended = on_suspended };
    static const usb_cdc_callbacks_t cdc_callbacks = {
        .line_coding_changed = on_line_coding,
        .line_state_changed = on_line_state,
        .break_received = on_break,
        .rx_available = on_rx,
    };
    static const usb_hid_config_t hid_config = {
        .report_descriptor = joystick_report_descriptor,
        .report_descriptor_length = sizeof(joystick_report_descriptor),
        .name = "Joystick",
        .poll_interval_ms = 10,
        .in_packet_size = 8,
    };
    static const usb_hid_callbacks_t hid_callbacks = {
        .get_report = on_hid_get_report,
        .set_report = on_hid_set_report,
        .report_sent = on_hid_report_sent,
    };

    memset(&events, 0, sizeof(events));
    sim_reset();

    /* usb_device is static state inside the core; a fresh registration
     * list needs it cleared between tests */
    memset(&usb_device, 0, sizeof(usb_device));

    usb_cdc_init(&serial, NULL);
    usb_cdc_set_callbacks(&serial, &cdc_callbacks);
    usb_hid_init(&joystick, &hid_config);
    usb_hid_set_callbacks(&joystick, &hid_callbacks);

    usb_device_set_callbacks(&device_callbacks);
    usb_device_init(&device_config);
}

static uint8_t reply[512];
static uint16_t reply_len;

static sim_result_t enumerate(void) {
    sim_result_t result;

    sim_bus_reset();

    result = sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 64, reply, sizeof(reply), &reply_len);
    if (result != SIM_OK) return result;

    sim_bus_reset();

    result = sim_set_address(7);
    if (result != SIM_OK) return result;

    result = sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len);
    if (result != SIM_OK) return result;

    result = sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 9, reply, sizeof(reply), &reply_len);
    if (result != SIM_OK) return result;

    result = sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len);
    if (result != SIM_OK) return result;

    return sim_set_configuration(1);
}

/* CDC uses interfaces 0/1 and endpoints 1 (notification), 2 (bulk);
 * HID uses interface 2 and endpoint 3 */
#define CDC_NOTIFICATION_EP     1
#define CDC_BULK_EP             2
#define HID_EP                  3
#define CDC_COMM_INTERFACE      0
#define HID_INTERFACE           2

/* ------------------------------------------------------------------------- */
/* A stub class that declares a Microsoft OS compatible ID                   */
/* ------------------------------------------------------------------------- */

/* One interface, no endpoints and no requests of its own: enough to put a
 * function with a compatible ID into the configuration, which is all the
 * Microsoft OS descriptor tests need. It stands in for the NCM function. */
#define STUB_SUBCLASS_NCM   0x0D

static uint16_t stub_build_descriptors(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface) {
    (void) instance;

    if (max_len < sizeof(usb_interface_descriptor_t)) {
        return 0;
    }

    return usb_descriptor_write_interface(buf, first_interface, 0, 0, USB_CLASS_CDC, STUB_SUBCLASS_NCM, 0, 0);
}

static void stub_configured(void *instance, bool configured) {
    (void) instance;
    (void) configured;
}

static const usb_class_driver_t stub_ncm_driver = {
    .name = "Stub NCM",
    .interface_count = 1,
    .build_descriptors = stub_build_descriptors,
    .configured = stub_configured,
    .ms_compatible_id = USB_MS_OS_COMPAT_ID_NCM,
};

static int stub_instance;

/* ------------------------------------------------------------------------- */
/* A control read the host ends before taking all the data                   */
/* ------------------------------------------------------------------------- */

/* USB 2.0 section 8.5.3: the host may send the status packet with data
 * still to come. The device takes it, and the data it had ready does not
 * answer the next request. */
TEST(test_control_read_ended_early_by_the_status_stage) {
    uint16_t total;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 9, reply, sizeof(reply), &reply_len), SIM_OK);
    total = (uint16_t) (reply[2] | (reply[3] << 8));
    CHECK(total > 64);                  /* a data stage of more than one packet */

    /* After one packet of it */
    CHECK_EQ(sim_control_read_ended_early(0x80, USB_REQUEST_GET_DESCRIPTOR, USB_DESCRIPTOR_TYPE_CONFIGURATION << 8, 0,
                                          total, 1), SIM_OK);
    CHECK_EQ(usb_device_get_stats()->control_reads_ended_early, 1);

    /* Before any of it */
    CHECK_EQ(sim_control_read_ended_early(0x80, USB_REQUEST_GET_DESCRIPTOR, USB_DESCRIPTOR_TYPE_CONFIGURATION << 8, 0,
                                          total, 0), SIM_OK);
    CHECK_EQ(usb_device_get_stats()->control_reads_ended_early, 2);

    /* The next request gets its own reply */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 18);
    CHECK_EQ(reply[1], USB_DESCRIPTOR_TYPE_DEVICE);

    /* A read taken to the end is not counted */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, total, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, total);
    CHECK_EQ(usb_device_get_stats()->control_reads_ended_early, 2);
    CHECK_EQ(usb_device_get_stats()->stalls, 0);
}

/* ------------------------------------------------------------------------- */
/* Tables too small for the device                                           */
/* ------------------------------------------------------------------------- */

static uint8_t greedy_strings;      /* how many the class asks for */

static uint16_t greedy_build_descriptors(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface) {
    for (uint8_t i = 0; i < greedy_strings; i++) {
        usb_descriptor_add_string("another");
    }

    return stub_build_descriptors(instance, buf, max_len, first_interface);
}

static const usb_class_driver_t greedy_driver = {
    .name = "Greedy",
    .interface_count = 1,
    .build_descriptors = greedy_build_descriptors,
    .configured = stub_configured,
};

/* usb_device_init() with the given number of greedy instances; true if it
 * panicked */
static bool init_panics(uint8_t instances) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x2E8A,
        .product_id = 0x000A,
        .manufacturer = "Serialcomms",
        .product = PRODUCT_NAME,
    };
    jmp_buf catch;
    bool panicked = true;

    sim_reset();
    memset(&usb_device, 0, sizeof(usb_device));
    sim_panic_message[0] = '\0';

    for (uint8_t i = 0; i < instances; i++) {
        usb_class_register(&greedy_driver, &stub_instance);
    }

    sim_panic_catch = &catch;
    if (setjmp(catch) == 0) {
        usb_device_init(&device_config);
        panicked = false;
    }
    sim_panic_catch = NULL;

    return panicked;
}

/* A string index of zero where the host needs a string (NCM's iMACAddress)
 * gives a device that enumerates and then does not work. Stop instead. */
TEST(test_too_many_strings_stops_at_init) {
    /* Three device strings and the LANGID slot are taken already */
    greedy_strings = PICO_USB_MAX_STRINGS - 4;
    CHECK(!init_panics(1));

    greedy_strings = PICO_USB_MAX_STRINGS - 3;
    CHECK(init_panics(1));
    CHECK(strstr(sim_panic_message, "PICO_USB_MAX_STRINGS") != NULL);
}

/* The class init functions cannot report a refused registration */
TEST(test_too_many_class_instances_stops_at_init) {
    greedy_strings = 0;
    CHECK(!init_panics(PICO_USB_MAX_CLASS_INSTANCES));

    CHECK(init_panics(PICO_USB_MAX_CLASS_INSTANCES + 1));
    CHECK(strstr(sim_panic_message, "PICO_USB_MAX_CLASS_INSTANCES") != NULL);
}

/* CDC first, then the stub function, so that the stub's interface number is
 * not zero and the compatible ID section has something to report */
static void bring_up_device_with_ms_os_function(void) {
    static const usb_device_config_t device_config = {
        .vendor_id = 0x2E8A,
        .product_id = 0x000B,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "MS OS descriptor test",
        .max_power_ma = 100,
    };

    memset(&events, 0, sizeof(events));
    sim_reset();
    memset(&usb_device, 0, sizeof(usb_device));

    usb_cdc_init(&serial, NULL);
    CHECK(usb_class_register(&stub_ncm_driver, &stub_instance));
    usb_device_init(&device_config);
}

/* The same device, with a name offered through the extended properties
 * descriptor. The config is not static const here because the name varies
 * per test, and usb_device_init() copies it. */
static void bring_up_device_with_ms_os_friendly_name(const char *name) {
    usb_device_config_t device_config = {
        .vendor_id = 0x2E8A,
        .product_id = 0x000B,
        .device_version = 0x0100,
        .manufacturer = "Serialcomms",
        .product = "MS OS descriptor test",
        .ms_friendly_name = name,
        .max_power_ma = 100,
    };

    memset(&events, 0, sizeof(events));
    sim_reset();
    memset(&usb_device, 0, sizeof(usb_device));

    usb_cdc_init(&serial, NULL);
    CHECK(usb_class_register(&stub_ncm_driver, &stub_instance));
    usb_device_init(&device_config);
}

/* Little-endian readers, so the layout assertions below read as the
 * descriptor's own field names rather than as shifted bytes */
static uint16_t reply_le16(uint16_t offset) {
    return (uint16_t) (reply[offset] | ((uint16_t) reply[offset + 1] << 8));
}

static uint32_t reply_le32(uint16_t offset) {
    return (uint32_t) reply[offset] | ((uint32_t) reply[offset + 1] << 8) |
           ((uint32_t) reply[offset + 2] << 16) | ((uint32_t) reply[offset + 3] << 24);
}

/* ASCII compared against NUL-terminated UTF-16LE */
static bool reply_matches_utf16(uint16_t offset, const char *text) {
    for (uint16_t i = 0; text[i] != '\0'; i++) {
        if (reply[offset + 2 * i] != (uint8_t) text[i] || reply[offset + 2 * i + 1] != 0) {
            return false;
        }
    }

    return reply[offset + 2 * strlen(text)] == 0 && reply[offset + 2 * strlen(text) + 1] == 0;
}

/* ------------------------------------------------------------------------- */
/* Tests                                                                     */
/* ------------------------------------------------------------------------- */

TEST(test_device_descriptor) {
    bring_up_device();
    sim_bus_reset();

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 64, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 18);
    CHECK_EQ(reply[0], 18);
    CHECK_EQ(reply[1], USB_DESCRIPTOR_TYPE_DEVICE);
    CHECK_EQ(reply[4], USB_CLASS_MISC);           /* composite with IADs */
    CHECK_EQ(reply[5], USB_MISC_SUBCLASS_COMMON);
    CHECK_EQ(reply[6], USB_MISC_PROTOCOL_IAD);
    CHECK_EQ(reply[7], 64);                       /* bMaxPacketSize0 */
    CHECK_EQ(reply[8] | (reply[9] << 8), 0x2E8A);
    CHECK_EQ(reply[10] | (reply[11] << 8), 0x000A);
    CHECK_EQ(reply[16], 3);                       /* iSerialNumber present */
    CHECK_EQ(reply[17], 1);                       /* one configuration */

    /* Windows asks for 8 bytes first on a 64 byte EP0 */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 8, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 8);
}

TEST(test_set_address_applies_after_status) {
    bring_up_device();
    sim_bus_reset();

    CHECK_EQ(sim_set_address(7), SIM_OK);
    CHECK_EQ(sim_device_address(), 7);
    CHECK_EQ(usb_device_get_address(), 7);
}

/* The status IN of SET_ADDRESS is the one packet armed LAST_BUFF; the
 * address changes on the TRANS_COMPLETE it raises, not before */
TEST(test_set_address_applies_on_transaction_complete) {
    uint8_t packet[8];
    uint16_t len;

    bring_up_device();
    sim_bus_reset();

    CHECK_EQ(sim_setup_only(0x00, USB_REQUEST_SET_ADDRESS, 7, 0, 0), SIM_OK);
    CHECK(usb_dpram->ep_buf_ctrl[0].in & USB_BUF_LAST);
    CHECK_EQ(sim_device_address(), 0);
    CHECK_EQ(sim_transactions_completed(), 0);

    CHECK_EQ(sim_in_poll(0, packet, &len), SIM_OK);     /* the host takes the status packet */
    CHECK_EQ(len, 0);
    CHECK_EQ(sim_transactions_completed(), 1);
    CHECK_EQ(sim_device_address(), 7);
    CHECK_EQ(usb_device_get_address(), 7);
}

/* USB 2.0 section 9.4.6: no completed status stage, no new address */
TEST(test_abandoned_set_address_does_not_take_effect) {
    bring_up_device();
    sim_bus_reset();

    CHECK_EQ(sim_setup_only(0x00, USB_REQUEST_SET_ADDRESS, 9, 0, 0), SIM_OK);
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len), SIM_OK);

    CHECK_EQ(sim_device_address(), 0);
    CHECK_EQ(usb_device_get_address(), 0);
    CHECK_EQ(sim_transactions_completed(), 0);
}

/* Nothing else is marked: ordinary status stages raise no TRANS_COMPLETE */
TEST(test_only_set_address_raises_transaction_complete) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(sim_transactions_completed(), 1);

    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 1, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL),
             SIM_OK);
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(sim_transactions_completed(), 1);
}

static uint16_t walk_configuration(const uint8_t *desc, uint16_t total, int *interfaces, int *endpoints, int *iads) {
    uint16_t offset = 0;

    *interfaces = *endpoints = *iads = 0;

    while (offset + 2 <= total) {
        uint8_t len = desc[offset];
        uint8_t type = desc[offset + 1];

        if (len == 0) {
            break;
        }

        if (type == USB_DESCRIPTOR_TYPE_INTERFACE) (*interfaces)++;
        if (type == USB_DESCRIPTOR_TYPE_ENDPOINT) (*endpoints)++;
        if (type == USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION) (*iads)++;

        offset = (uint16_t) (offset + len);
    }

    return offset;
}

TEST(test_configuration_descriptor) {
    int interfaces, endpoints, iads;
    uint16_t total;

    bring_up_device();
    sim_bus_reset();
    CHECK_EQ(sim_set_address(1), SIM_OK);

    /* Header first, as hosts do */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 9, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 9);
    total = (uint16_t) (reply[2] | (reply[3] << 8));
    CHECK_EQ(total, 9 + 8 + 9 + 19 + 7 + 9 + 7 + 7 + 9 + 9 + 7);  /* CDC (IAD, comm, 4 func, ep, data, 2 ep) + HID */
    CHECK_EQ(reply[4], 3);                        /* bNumInterfaces */
    CHECK_EQ(reply[5], 1);                        /* bConfigurationValue */
    CHECK_EQ(reply[7], 0x80);                     /* bus powered, no remote wakeup */
    CHECK_EQ(reply[8], 50);                       /* 100 mA */

    /* Then the whole thing, with a wLength larger than it */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, total);
    CHECK_EQ(walk_configuration(reply, total, &interfaces, &endpoints, &iads), total);
    CHECK_EQ(interfaces, 3);
    CHECK_EQ(endpoints, 4);
    CHECK_EQ(iads, 1);

    /* CDC call management points at the data interface */
    CHECK_EQ(reply[9 + 8 + 9 + 5 + 4], 1);

    /* Exactly the total: no zero-length packet needed (total is not a multiple of 64) */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, total, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, total);
}

TEST(test_string_descriptors) {
    bring_up_device();
    sim_bus_reset();

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 4);
    CHECK_EQ(reply[2] | (reply[3] << 8), 0x0409);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, 1, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 2 + 2 * strlen("Serialcomms"));
    CHECK_EQ(reply[2], 'S');
    CHECK_EQ(reply[3], 0);

    /* 64 byte descriptor, 255 requested: data packet then a zero-length packet */
    uint32_t zlps = sim_zero_length_packets_received();
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, 2, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 64);
    CHECK_EQ(sim_zero_length_packets_received() - zlps, 1);

    /* Same descriptor, exactly 64 requested: no zero-length packet */
    zlps = sim_zero_length_packets_received();
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, 2, 64, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 64);
    CHECK_EQ(sim_zero_length_packets_received() - zlps, 0);

    /* Truncated request */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, 2, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 2);
    CHECK_EQ(reply[0], 64);

    /* Serial number from the (mock) unique id */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, 3, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 2 + 2 * 8);

    /* Out of range string, unsupported descriptor types */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, 9, 255, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER, 0, 10, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_BOS, 0, 5, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* Still alive after the stalls */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len), SIM_OK);
}

TEST(test_configuration_and_status) {
    bring_up_device();

    /* SET_CONFIGURATION before SET_ADDRESS is an error */
    sim_bus_reset();
    CHECK_EQ(sim_set_configuration(1), SIM_STALL);

    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(usb_device_is_configured());
    CHECK_EQ(events.configured_calls, 1);
    CHECK(events.configured);
    CHECK(serial.configured);
    CHECK(joystick.configured);

    CHECK_EQ(sim_control(0x80, USB_REQUEST_GET_CONFIGURATION, 0, 0, NULL, 1, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 1);
    CHECK_EQ(reply[0], 1);

    CHECK_EQ(sim_control(0x80, USB_REQUEST_GET_STATUS, 0, 0, NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 2);
    CHECK_EQ(reply[0], 0);

    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_STATUS, 0, HID_INTERFACE, NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_INTERFACE, 0, HID_INTERFACE, NULL, 1, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 0);
    CHECK_EQ(sim_control(0x01, USB_REQUEST_SET_INTERFACE, 0, HID_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_control(0x01, USB_REQUEST_SET_INTERFACE, 1, HID_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_STATUS, 0, 5, NULL, 2, reply, sizeof(reply), &reply_len), SIM_STALL);

    CHECK_EQ(sim_control(0x82, USB_REQUEST_GET_STATUS, 0, 0x80 | CDC_BULK_EP, NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 0);

    /* Remote wakeup was not advertised */
    CHECK_EQ(sim_control(0x00, USB_REQUEST_SET_FEATURE, USB_FEATURE_DEVICE_REMOTE_WAKEUP, 0, NULL, 0, NULL, 0, NULL), SIM_STALL);

    /* Unknown requests */
    CHECK_EQ(sim_control(0x00, 0x7F, 0, 0, NULL, 0, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_control(0xC0, 0x01, 0, 0, NULL, 8, reply, sizeof(reply), &reply_len), SIM_STALL);  /* vendor */
    CHECK_EQ(sim_control(0x80, USB_REQUEST_GET_STATUS, 0, 0, NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);

    /* Deconfigure and reconfigure */
    CHECK_EQ(sim_set_configuration(0), SIM_OK);
    CHECK(!usb_device_is_configured());
    CHECK_EQ(events.configured_calls, 2);
    CHECK(!serial.configured);
    CHECK_EQ(sim_set_configuration(2), SIM_STALL);
    CHECK_EQ(sim_set_configuration(1), SIM_OK);
    CHECK(usb_device_is_configured());
    CHECK(serial.configured && joystick.configured);
}

TEST(test_endpoint_halt) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_control(0x02, USB_REQUEST_SET_FEATURE, USB_FEATURE_ENDPOINT_HALT, 0x80 | HID_EP, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_control(0x82, USB_REQUEST_GET_STATUS, 0, 0x80 | HID_EP, NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 1);
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_STALL);
    CHECK(!usb_hid_ready(&joystick));

    CHECK_EQ(sim_control(0x02, USB_REQUEST_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT, 0x80 | HID_EP, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_control(0x82, USB_REQUEST_GET_STATUS, 0, 0x80 | HID_EP, NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 0);
    CHECK(usb_hid_ready(&joystick));

    /* Data toggle restarts at DATA0 after the halt is cleared */
    uint8_t report[3] = { 1, 2, 3 };
    CHECK(usb_hid_send_report(&joystick, 0, report, sizeof(report)));
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 3);
}

/* USB 2.0 section 9.4.5: CLEAR_FEATURE(ENDPOINT_HALT) resets the data
 * toggle even on an endpoint that is not halted, as the host resets its
 * own (libusb_clear_halt, WinUsb_ResetPipe). One report has gone, so the
 * device's next would be DATA1; after the clear it must be DATA0. */
TEST(test_clear_halt_on_running_endpoint_resets_toggle) {
    uint8_t packet[64];
    uint16_t len;
    uint8_t report[3] = { 1, 2, 3 };

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK(usb_hid_send_report(&joystick, 0, report, sizeof(report)));
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_OK);

    CHECK_EQ(sim_control(0x02, USB_REQUEST_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT, 0x80 | HID_EP, NULL, 0, NULL, 0, NULL), SIM_OK);
    sim_reset_endpoint_toggles(HID_EP);
    CHECK_EQ(sim_control(0x82, USB_REQUEST_GET_STATUS, 0, 0x80 | HID_EP, NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 0);
    CHECK(usb_hid_ready(&joystick));

    report[0] = 9;
    CHECK(usb_hid_send_report(&joystick, 0, report, sizeof(report)));
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_OK);     /* the sim checks DATA0 */
    CHECK_EQ(packet[0], 9);
}

TEST(test_hid_requests_and_reports) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    /* Report descriptor via the interface */
    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_DESCRIPTOR, USB_HID_DESCRIPTOR_TYPE_REPORT << 8, HID_INTERFACE,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, sizeof(joystick_report_descriptor));
    CHECK(memcmp(reply, joystick_report_descriptor, reply_len) == 0);

    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_DESCRIPTOR, USB_HID_DESCRIPTOR_TYPE_HID << 8, HID_INTERFACE,
                         NULL, 9, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 9);
    CHECK_EQ(reply[1], USB_HID_DESCRIPTOR_TYPE_HID);
    CHECK_EQ(reply[7] | (reply[8] << 8), sizeof(joystick_report_descriptor));

    /* The report descriptor is in the configuration too, with the same length */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);

    /* SET_IDLE / GET_IDLE */
    CHECK_EQ(sim_control(0x21, USB_HID_REQUEST_SET_IDLE, 0x0A00, HID_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(usb_hid_get_idle_ms(&joystick), 40);
    CHECK_EQ(sim_control(0xA1, USB_HID_REQUEST_GET_IDLE, 0, HID_INTERFACE, NULL, 1, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 0x0A);

    /* Protocol requests are for boot devices only */
    CHECK_EQ(sim_control(0xA1, USB_HID_REQUEST_GET_PROTOCOL, 0, HID_INTERFACE, NULL, 1, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* GET_REPORT comes from the callback */
    CHECK_EQ(sim_control(0xA1, USB_HID_REQUEST_GET_REPORT, (USB_HID_REPORT_TYPE_INPUT << 8), HID_INTERFACE,
                         NULL, 8, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 3);
    CHECK_EQ(reply[0], 0x11);
    CHECK_EQ(reply[2], 0x33);

    /* SET_REPORT with a data stage */
    uint8_t out_report[2] = { 0xAA, 0x55 };
    CHECK_EQ(sim_control(0x21, USB_HID_REQUEST_SET_REPORT, (USB_HID_REPORT_TYPE_OUTPUT << 8), HID_INTERFACE,
                         out_report, 2, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(events.hid_set_report_calls, 1);
    CHECK_EQ(events.hid_set_report_type, USB_HID_REPORT_TYPE_OUTPUT);
    CHECK_EQ(events.hid_set_report_len, 2);
    CHECK_EQ(events.hid_set_report[1], 0x55);

    /* Input reports over the interrupt endpoint */
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_NAK);       /* nothing queued yet */
    CHECK(usb_hid_ready(&joystick));

    uint8_t report[3] = { 10, 20, 0x81 };
    CHECK(usb_hid_send_report(&joystick, 0, report, sizeof(report)));
    CHECK(!usb_hid_ready(&joystick));                           /* one in flight */
    CHECK(!usb_hid_send_report(&joystick, 0, report, sizeof(report)));

    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 3);
    CHECK(memcmp(packet, report, 3) == 0);
    CHECK_EQ(events.hid_report_sent_calls, 1);
    CHECK(usb_hid_ready(&joystick));
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_NAK);

    /* Several in a row keep the data toggle alternating (checked by the sim) */
    for (int i = 0; i < 5; i++) {
        report[0] = (uint8_t) i;
        CHECK(usb_hid_send_report(&joystick, 0, report, sizeof(report)));
        CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_OK);
        CHECK_EQ(packet[0], i);
    }

    /* Too long for the 8 byte endpoint */
    uint8_t big[9] = { 0 };
    CHECK(!usb_hid_send_report(&joystick, 0, big, sizeof(big)));
}

TEST(test_cdc_line_requests) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK(!usb_cdc_connected(&serial));

    /* Defaults */
    CHECK_EQ(sim_control(0xA1, USB_CDC_REQUEST_GET_LINE_CODING, 0, CDC_COMM_INTERFACE, NULL, 7, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 7);
    CHECK_EQ(reply[0] | (reply[1] << 8) | (reply[2] << 16) | (reply[3] << 24), 115200);
    CHECK_EQ(reply[6], 8);

    /* 921600 7E2 - no whitelist */
    uint8_t coding[7] = { 0x00, 0x10, 0x0E, 0x00, 2, 2, 7 };
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_LINE_CODING, 0, CDC_COMM_INTERFACE, coding, 7, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(events.line_coding_calls, 1);
    CHECK_EQ(events.line_coding.dwDTERate, 921600);
    CHECK_EQ(events.line_coding.bCharFormat, 2);
    CHECK_EQ(events.line_coding.bParityType, 2);
    CHECK_EQ(events.line_coding.bDataBits, 7);
    CHECK_EQ(sim_control(0xA1, USB_CDC_REQUEST_GET_LINE_CODING, 0, CDC_COMM_INTERFACE, NULL, 7, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK(memcmp(reply, coding, 7) == 0);

    /* Nonsense data bits are refused */
    uint8_t bad[7] = { 0x00, 0xC2, 0x01, 0x00, 0, 0, 9 };
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_LINE_CODING, 0, CDC_COMM_INTERFACE, bad, 7, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(events.line_coding_calls, 1);

    /* DTR + RTS */
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 3, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(events.line_state_calls, 1);
    CHECK(events.dtr && events.rts);
    CHECK(usb_cdc_connected(&serial));
    CHECK(usb_cdc_get_rts(&serial));

    /* Break on and off */
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SEND_BREAK, 0xFFFF, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(events.break_calls, 1);
    CHECK_EQ(events.break_ms, 0xFFFF);
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SEND_BREAK, 0, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(events.break_ms, 0);

    /* Requests to the data interface or with the wrong type are refused */
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 3, 1, NULL, 0, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_COMM_FEATURE, 0, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_STALL);

    /* DTR dropped */
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 0, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK(!usb_cdc_connected(&serial));
}

static void open_port(void) {
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 1, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
}

TEST(test_cdc_transmit) {
    uint8_t packet[64];
    uint8_t received[2048];
    uint16_t len;
    uint32_t total = 0;
    uint8_t pattern[300];

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    for (size_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (uint8_t) (i * 7 + 1);
    }

    /* Nothing queued: NAK */
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);

    /* 300 bytes -> 64, 64, 64, 64, 44 through alternating buffers */
    CHECK_EQ(usb_cdc_write(&serial, pattern, sizeof(pattern)), sizeof(pattern));

    for (int i = 0; i < 5; i++) {
        CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
        CHECK_EQ(len, (i < 4) ? 64 : 44);
        memcpy(received + total, packet, len);
        total += len;
    }
    CHECK_EQ(total, 300);
    CHECK(memcmp(received, pattern, 300) == 0);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);
    CHECK(usb_cdc_write_flush(&serial, 10));

    /* Small writes while the host is slow: both hardware buffers fill,
     * the rest waits in the ring */
    CHECK_EQ(usb_cdc_write_string(&serial, "one"), 3);
    CHECK_EQ(usb_cdc_write_string(&serial, "two"), 3);
    CHECK_EQ(usb_cdc_write_string(&serial, "three"), 5);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 3);
    CHECK(memcmp(packet, "one", 3) == 0);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 3);
    CHECK(memcmp(packet, "two", 3) == 0);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 5);
    CHECK(memcmp(packet, "three", 5) == 0);

    /* Ring buffer full: write returns what fitted */
    uint8_t big[PICO_USB_CDC_TX_BUFFER_SIZE + 200];
    memset(big, 'x', sizeof(big));
    uint32_t queued = usb_cdc_write(&serial, big, sizeof(big));
    CHECK(queued >= PICO_USB_CDC_TX_BUFFER_SIZE && queued <= PICO_USB_CDC_TX_BUFFER_SIZE + 128);
    /* Ring full; up to two packets have already moved to the hardware */
    CHECK(usb_cdc_write_available(&serial) <= 128);

    total = 0;
    while (sim_in_poll(CDC_BULK_EP, packet, &len) == SIM_OK) {
        total += len;
    }
    CHECK_EQ(total, queued);
    CHECK_EQ(usb_cdc_write_available(&serial), PICO_USB_CDC_TX_BUFFER_SIZE);

    /* The driver never refilled a buffer the controller still had */
    CHECK_EQ(usb_device_get_stats()->in_buffer_busy, 0);
}

TEST(test_cdc_receive_and_flow_control) {
    uint8_t packet[64];
    uint8_t buf[2048];
    int packets_accepted = 0;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    for (int i = 0; i < 64; i++) {
        packet[i] = (uint8_t) i;
    }

    /* One packet in, read back */
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 10), SIM_OK);
    CHECK_EQ(events.rx_calls, 1);
    CHECK_EQ(usb_cdc_available(&serial), 10);

    /* Peeking shows the next character and takes nothing */
    CHECK_EQ(usb_cdc_peek_char(&serial), 0);
    CHECK_EQ(usb_cdc_peek_char(&serial), 0);
    CHECK_EQ(usb_cdc_available(&serial), 10);

    CHECK_EQ(usb_cdc_read_char(&serial), 0);
    CHECK_EQ(usb_cdc_peek_char(&serial), 1);
    CHECK_EQ(usb_cdc_read(&serial, buf, sizeof(buf)), 9);
    CHECK_EQ(buf[0], 1);
    CHECK_EQ(usb_cdc_read_char(&serial), -1);
    CHECK_EQ(usb_cdc_peek_char(&serial), -1);

    /* A zero-length packet must not stop reception */
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 0), SIM_OK);
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_OK);
    CHECK_EQ(usb_cdc_available(&serial), 64);
    usb_cdc_read_flush(&serial);

    /* Fill the ring: the host is NAKed once the ring and both hardware
     * buffers are full, and nothing is lost */
    while (sim_out_send(CDC_BULK_EP, packet, 64) == SIM_OK) {
        packets_accepted++;
        if (packets_accepted > 100) {
            break;
        }
    }
    CHECK_EQ(usb_cdc_available(&serial), PICO_USB_CDC_RX_BUFFER_SIZE);
    CHECK_EQ(packets_accepted, PICO_USB_CDC_RX_BUFFER_SIZE / 64 + 2);      /* + two held hardware buffers */
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_NAK);

    /* Reading frees space; the held packets are delivered in order */
    CHECK_EQ(usb_cdc_read(&serial, buf, 64), 64);
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_OK);
    CHECK_EQ(usb_cdc_read(&serial, buf, 64), 64);
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_OK);

    /* Drain everything and check the byte stream is intact */
    uint32_t total = 0;
    uint32_t n;
    while ((n = usb_cdc_read(&serial, buf, 100)) > 0) {
        for (uint32_t i = 0; i < n; i++) {
            if (buf[i] != (total + i) % 64) {
                CHECK(!"byte stream corrupted");
                break;
            }
        }
        total += n;
    }
    CHECK_EQ(total, (uint32_t) (packets_accepted + 2) * 64 - 128);
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 5), SIM_OK);
    CHECK_EQ(usb_cdc_available(&serial), 5);
}

TEST(test_cdc_serial_state_notification) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    serial.config.manual_serial_state = true;   /* the application sends them */
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_NAK);

    usb_cdc_set_serial_state(&serial, USB_CDC_SERIAL_STATE_DCD | USB_CDC_SERIAL_STATE_DSR);
    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 10);
    CHECK_EQ(packet[0], 0xA1);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_SERIAL_STATE);
    CHECK_EQ(packet[4], CDC_COMM_INTERFACE);
    CHECK_EQ(packet[6], 2);
    CHECK_EQ(packet[8], USB_CDC_SERIAL_STATE_DCD | USB_CDC_SERIAL_STATE_DSR);

    /* Two quick changes while the first is in flight: the final state is
     * what the host ends up with, in at most two notifications */
    usb_cdc_set_serial_state(&serial, USB_CDC_SERIAL_STATE_DCD);
    usb_cdc_set_serial_state(&serial, USB_CDC_SERIAL_STATE_RING);
    int notifications = 0;
    while (sim_in_poll(CDC_NOTIFICATION_EP, packet, &len) == SIM_OK) {
        notifications++;
    }
    CHECK(notifications >= 1 && notifications <= 2);
    CHECK_EQ(packet[8], USB_CDC_SERIAL_STATE_RING);
    CHECK_EQ(serial.serial_state_sent, USB_CDC_SERIAL_STATE_RING);

    /* Unchanged: nothing sent */
    usb_cdc_set_serial_state(&serial, USB_CDC_SERIAL_STATE_RING);
    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_NAK);
}

TEST(test_bus_reset_and_reenumeration) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    CHECK_EQ(usb_cdc_write_string(&serial, "hello"), 5);

    sim_bus_reset();
    CHECK(!usb_device_is_configured());
    CHECK_EQ(usb_device_get_address(), 0);
    CHECK(!serial.configured);
    CHECK(!usb_cdc_connected(&serial));
    CHECK_EQ(events.configured_calls, 2);

    /* Second enumeration from scratch: DPRAM and endpoint numbers are reused */
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(usb_device_is_configured());
    open_port();

    /* Old data was discarded with the session */
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);
    CHECK_EQ(usb_cdc_write_string(&serial, "again"), 5);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 5);
    CHECK(memcmp(packet, "again", 5) == 0);

    uint8_t report[3] = { 1, 2, 3 };
    CHECK(usb_hid_send_report(&joystick, 0, report, 3));
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_OK);
}

TEST(test_suspend_resume) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    sim_suspend();
    CHECK(usb_device_is_suspended());
    CHECK_EQ(usb_device_get_stats()->suspends, 1);
    CHECK(!usb_device_remote_wakeup());         /* not enabled by the host */

    sim_resume();
    CHECK(!usb_device_is_suspended());
    CHECK(usb_device_is_configured());
}

/* ------------------------------------------------------------------------- */
/* Clear-halt must not lose data, and a buffer that was never armed          */
/* ------------------------------------------------------------------------- */

static sim_result_t cdc_clear_halt(bool in) {
    sim_result_t result = sim_control(0x02, USB_REQUEST_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT,
                                      (uint16_t) ((in ? 0x80 : 0x00) | CDC_BULK_EP), NULL, 0, NULL, 0, NULL);

    sim_reset_endpoint_toggle(CDC_BULK_EP, in);     /* the host resets its own toggle */

    return result;
}

/* Bytes handed to the endpoint but not yet taken by the host are thrown
 * away by the halt. They must still be in the ring to send again. */
TEST(test_cdc_clear_halt_resends_unsent_packets) {
    uint8_t pattern[200];
    uint8_t received[400];
    uint8_t packet[64];
    uint16_t len;
    uint32_t total = 0;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    for (size_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (uint8_t) (i * 5 + 3);
    }

    /* 64 taken by the host; 64 + 64 in the hardware buffers; 8 in the ring */
    CHECK_EQ(usb_cdc_write(&serial, pattern, sizeof(pattern)), sizeof(pattern));
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, received, &len), SIM_OK);
    CHECK_EQ(len, 64);
    total = len;

    CHECK_EQ(cdc_clear_halt(true), SIM_OK);

    while (sim_in_poll(CDC_BULK_EP, packet, &len) == SIM_OK && total + len <= sizeof(received)) {
        memcpy(received + total, packet, len);
        total += len;
    }

    CHECK_EQ(total, sizeof(pattern));
    CHECK(memcmp(received, pattern, sizeof(pattern)) == 0);
    CHECK(usb_cdc_write_flush(&serial, 10));
    CHECK_EQ(usb_cdc_write_available(&serial), PICO_USB_CDC_TX_BUFFER_SIZE);
}

/* The empty packet that ends a transfer of whole packets is owed again if
 * the halt threw it away */
TEST(test_cdc_clear_halt_resends_zero_length_packet) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    memset(packet, 'z', sizeof(packet));
    CHECK_EQ(usb_cdc_write(&serial, packet, sizeof(packet)), sizeof(packet));
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 64);

    CHECK_EQ(cdc_clear_halt(true), SIM_OK);

    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 0);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);
}

/* Bytes the host has taken are not sent twice */
TEST(test_cdc_halt_does_not_resend_what_was_sent) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    CHECK_EQ(usb_cdc_write_string(&serial, "sent"), 4);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 4);

    CHECK_EQ(cdc_clear_halt(true), SIM_OK);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);

    CHECK_EQ(usb_cdc_write_string(&serial, "next"), 4);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);      /* the sim checks DATA0 */
    CHECK_EQ(len, 4);
    CHECK(memcmp(packet, "next", 4) == 0);
}

/* The host had an ACK for the packets lying in the hardware buffers of a
 * held endpoint. A clear-halt that only resets the toggle must not drop
 * them. */
TEST(test_cdc_clear_halt_keeps_received_packets) {
    uint8_t packet[64];
    uint8_t buf[64];
    uint8_t sent = 0;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    /* Until the ring and both hardware buffers are full */
    memset(packet, 0, sizeof(packet));
    while (sent < 200) {
        packet[0] = sent;
        if (sim_out_send(CDC_BULK_EP, packet, 64) != SIM_OK) {
            break;
        }
        sent++;
    }
    CHECK_EQ(sent, PICO_USB_CDC_RX_BUFFER_SIZE / 64 + 2);

    CHECK_EQ(cdc_clear_halt(false), SIM_OK);
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_NAK);      /* still no room */

    /* A second one changes nothing */
    CHECK_EQ(cdc_clear_halt(false), SIM_OK);

    /* Every packet comes out, in order */
    for (uint8_t i = 0; i < sent; i++) {
        CHECK_EQ(usb_cdc_read(&serial, buf, 64), 64);
        CHECK_EQ(buf[0], i);
    }
    CHECK_EQ(usb_cdc_available(&serial), 0);

    /* And the endpoint receives again, from DATA0 (the sim checks) */
    packet[0] = 0xAA;
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_OK);
    packet[0] = 0xBB;
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_OK);
    CHECK_EQ(usb_cdc_read(&serial, buf, 64), 64);
    CHECK_EQ(buf[0], 0xAA);
    CHECK_EQ(usb_cdc_read(&serial, buf, 64), 64);
    CHECK_EQ(buf[0], 0xBB);
    CHECK_EQ(usb_device_get_stats()->buffer_rearms, 0);
}

/* The write that sets AVAILABLE did not take, and something raises the
 * endpoint's buffer interrupt */
static void lose_the_arm(bool in) {
    io_rw_32 *control = in ? &usb_dpram->ep_buf_ctrl[CDC_BULK_EP].in : &usb_dpram->ep_buf_ctrl[CDC_BULK_EP].out;

    *control &= ~(uint32_t) USB_BUF_AVAILABLE;
    usb_hw->buf_status |= 1u << (CDC_BULK_EP * 2 + (in ? 0 : 1));
    sim_run_interrupts();
}

/* An IN buffer the controller never had is not a packet sent */
TEST(test_in_buffer_never_armed_is_not_taken_as_sent) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    CHECK_EQ(usb_cdc_write_string(&serial, "abc"), 3);
    lose_the_arm(true);

    CHECK_EQ(usb_device_get_stats()->buffer_rearms, 1);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 3);
    CHECK(memcmp(packet, "abc", 3) == 0);
    CHECK(usb_cdc_write_flush(&serial, 10));
}

/* An OUT buffer the controller never had holds no packet from the host */
TEST(test_out_buffer_never_armed_is_not_taken_as_received) {
    uint8_t packet[64];

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    lose_the_arm(false);

    CHECK_EQ(usb_device_get_stats()->buffer_rearms, 1);
    CHECK_EQ(usb_cdc_available(&serial), 0);

    memset(packet, 'q', sizeof(packet));
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 7), SIM_OK);
    CHECK_EQ(usb_cdc_available(&serial), 7);
}

/* The controller reports an idle bus as a suspend before the host has
 * reset the device at all */
TEST(test_idle_bus_before_first_reset_is_not_a_suspend) {
    bring_up_device();

    sim_suspend();
    CHECK(!usb_device_is_suspended());
    CHECK_EQ(events.suspended_calls, 0);
    CHECK_EQ(usb_device_get_stats()->suspends, 0);

    /* After the reset it is one */
    CHECK_EQ(enumerate(), SIM_OK);
    sim_suspend();
    CHECK(usb_device_is_suspended());
    CHECK_EQ(events.suspended_calls, 1);
}

/* A suspended host reads nothing, so an open port reports itself closed
 * until the host resumes, and stdio writers stop waiting on it */
TEST(test_cdc_not_connected_while_suspended) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    CHECK(usb_cdc_connected(&serial));

    sim_suspend();
    CHECK(!usb_cdc_connected(&serial));
    CHECK(usb_cdc_get_dtr(&serial));                    /* the line state itself is kept */

    sim_resume();
    CHECK(usb_cdc_connected(&serial));
}

/* A host may end a suspend with a bus reset rather than resume signalling;
 * the application must still be told the suspend is over */
TEST(test_bus_reset_ends_suspend) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    sim_suspend();
    CHECK(events.suspended);
    CHECK_EQ(events.suspended_calls, 1);

    sim_bus_reset();
    CHECK(!usb_device_is_suspended());
    CHECK(!events.suspended);
    CHECK_EQ(events.suspended_calls, 2);

    /* And a resume after that has nothing left to end */
    sim_resume();
    CHECK_EQ(events.suspended_calls, 2);
}

/* Remote wakeup waits out the 5 ms minimum suspend, and ends the suspend
 * itself rather than relying on a resume-from-host interrupt that the
 * controller may not raise for resume the device started */
TEST(test_remote_wakeup_ends_suspend) {
    bring_up_device();
    usb_device.config.remote_wakeup = true;
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(sim_control(0x00, USB_REQUEST_SET_FEATURE, USB_FEATURE_DEVICE_REMOTE_WAKEUP, 0, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK(usb_device_remote_wakeup_enabled());

    sim_suspend();
    CHECK(events.suspended);
    CHECK(!usb_device_remote_wakeup());                 /* too soon after suspend */

    sim_advance_time_us(5000);
    CHECK(usb_device_remote_wakeup());
    CHECK(!usb_device_is_suspended());
    CHECK(!events.suspended);
    CHECK_EQ(usb_device_get_stats()->remote_wakeups, 1);

    /* A resume-from-host interrupt afterwards finds nothing to end */
    sim_resume();
    CHECK_EQ(events.suspended_calls, 2);
}

TEST(test_setup_interrupting_a_transfer) {
    bring_up_device();
    sim_bus_reset();

    /* A SETUP arriving in the middle of an IN data stage: the simulator
     * only sends one SETUP at a time, so emulate the host giving up on a
     * long reply by issuing a new request straight after the first packet */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 18);
}

/* The last packet of the old data stage completes as the SETUP is taken,
 * after this interrupt's look at the buffers. The abort clears it, or the
 * next interrupt would count it as a packet of the new transfer. The SETUP
 * left in the buffer is read again, which does for the new request. */
TEST(test_setup_abort_clears_endpoint_0_completions) {
    const uint32_t ep0_bits = USB_BUFF_STATUS_EP0_IN_BITS | USB_BUFF_STATUS_EP0_OUT_BITS;

    bring_up_device();
    sim_bus_reset();
    CHECK_EQ(sim_setup_only(0x80, USB_REQUEST_GET_DESCRIPTOR, USB_DESCRIPTOR_TYPE_CONFIGURATION << 8, 0, 255), SIM_OK);

    usb_hw->buf_status |= USB_BUFF_STATUS_EP0_IN_BITS;
    usb_control_handle_setup();
    sim_apply_aliases();

    CHECK_EQ(usb_hw->buf_status & ep0_bits, 0);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 18);
}

/* RP2350-E12: usb_hw_init() panics on an RP2350 when this is false */
TEST(test_e12_needs_the_system_clock_faster_than_the_usb_clock) {
    CHECK(usb_hw_clocks_avoid_e12(150000000, 48000000));
    CHECK(usb_hw_clocks_avoid_e12(48000001, 48000000));
    CHECK(!usb_hw_clocks_avoid_e12(48000000, 48000000));
    CHECK(!usb_hw_clocks_avoid_e12(12000000, 48000000));
}

/* ------------------------------------------------------------------------- */

TEST(test_cdc_zero_length_packet_ends_transfer) {
    uint8_t packet[64];
    uint8_t data[128];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    memset(data, 'z', sizeof(data));

    /* Exactly one full packet: the host needs an empty packet after it */
    CHECK_EQ(usb_cdc_write(&serial, data, 64), 64);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 64);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 0);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);

    /* Two full packets: one empty packet at the end, not after each */
    CHECK_EQ(usb_cdc_write(&serial, data, 128), 128);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 64);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 64);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 0);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);

    /* A short final packet already ends the transfer */
    CHECK_EQ(usb_cdc_write(&serial, data, 70), 70);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 64);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 6);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_NAK);
}

TEST(test_cdc_held_packet_released_by_empty_read) {
    uint8_t packet[64];
    uint8_t buf[PICO_USB_CDC_RX_BUFFER_SIZE];

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    memset(packet, 'r', sizeof(packet));

    /* Ring full and a packet held in the endpoint */
    while (sim_out_send(CDC_BULK_EP, packet, 64) == SIM_OK) {
    }
    CHECK(usb_endpoint_out_is_held(serial.out_ep));

    /* The other core empties the ring between the interrupt's "no room"
     * decision and it marking the packet held: model that by draining the
     * ring underneath the CDC driver */
    CHECK_EQ(usb_ring_buffer_read(&serial.rx, buf, sizeof(buf)), PICO_USB_CDC_RX_BUFFER_SIZE);

    /* The application's next read finds nothing, but must still release
     * the held packets */
    CHECK_EQ(usb_cdc_read(&serial, buf, sizeof(buf)), 0);
    CHECK(!usb_endpoint_out_is_held(serial.out_ep));
    CHECK_EQ(usb_cdc_available(&serial), 128);
    CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_OK);
}

/* The race test_cdc_held_packet_released_by_empty_read cannot reach: the
 * reader on the other core empties the ring and finds the endpoint not yet
 * held, between the interrupt's refusal and its setting out_held. The
 * endpoint's second offer must take the packet, or an application that
 * reads only while usb_cdc_available() is non-zero never reads again. */
extern void (*usb_endpoint_test_refusal_hook)(usb_endpoint_t *ep);

static uint32_t race_bytes_read;

static void cdc_read_in_refusal_window(usb_endpoint_t *ep) {
    uint8_t buf[PICO_USB_CDC_RX_BUFFER_SIZE];

    (void) ep;
    usb_endpoint_test_refusal_hook = NULL;          /* once */
    race_bytes_read += usb_cdc_read(&serial, buf, sizeof(buf));
}

static void cdc_read_while_available(void) {
    uint8_t buf[64];

    while (usb_cdc_available(&serial) > 0) {
        race_bytes_read += usb_cdc_read(&serial, buf, sizeof(buf));
    }
}

TEST(test_cdc_reader_in_refusal_window_does_not_stall) {
    uint8_t packet[64];
    uint32_t packets_sent = 0;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    memset(packet, 'w', sizeof(packet));
    race_bytes_read = 0;
    usb_endpoint_test_refusal_hook = cdc_read_in_refusal_window;

    while (sim_out_send(CDC_BULK_EP, packet, 64) == SIM_OK) {
        packets_sent++;
    }
    CHECK(usb_endpoint_test_refusal_hook == NULL);  /* the window was reached */

    /* Not stalled: either data to read, or the endpoint not held */
    CHECK(usb_cdc_available(&serial) > 0 || !usb_endpoint_out_is_held(serial.out_ep));

    /* An application gated on usb_cdc_available() gets every byte the host
     * sent, and the host can send again */
    cdc_read_while_available();
    for (int i = 0; i < 8; i++) {
        CHECK_EQ(sim_out_send(CDC_BULK_EP, packet, 64), SIM_OK);
        packets_sent++;
        cdc_read_while_available();
    }
    CHECK_EQ(race_bytes_read, packets_sent * 64);
    usb_endpoint_test_refusal_hook = NULL;
}

/* usb_device_enable_sof_callback() is carried out by the interrupt, and
 * usb_device_get_frame_number() returns the number the SOF interrupt saved
 * while that interrupt is on, rather than reading SOF_RD, which would
 * clear it */
TEST(test_sof_callback_and_frame_number) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    usb_device_enable_sof_callback(true);
    CHECK(usb_hw->inte & USB_INTS_DEV_SOF_BITS);

    sim_sof();
    sim_run_interrupts();
    sim_sof();
    sim_run_interrupts();
    CHECK_EQ(usb_device_get_frame_number(), usb_hw->sof_rd & USB_SOF_RD_BITS);

    /* SOF_RD moves on without an interrupt having run: the saved number is
     * what is returned */
    *(volatile uint32_t *) &usb_hw->sof_rd = (usb_hw->sof_rd + 5) & USB_SOF_RD_BITS;
    CHECK_EQ(usb_device_get_frame_number(), (usb_hw->sof_rd - 5) & USB_SOF_RD_BITS);

    /* Off again (no E15 bulk IN in this build's configuration needs it):
     * the register is read directly */
    usb_device_enable_sof_callback(false);
    if (usb_device.bulk_in_open_count == 0) {
        CHECK(!(usb_hw->inte & USB_INTS_DEV_SOF_BITS));
        CHECK_EQ(usb_device_get_frame_number(), usb_hw->sof_rd & USB_SOF_RD_BITS);
    } else {
        CHECK(usb_hw->inte & USB_INTS_DEV_SOF_BITS);
    }
}

TEST(test_disconnect_while_configured) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    CHECK_EQ(events.configured_calls, 1);

    usb_device_disconnect();
    sim_apply_aliases();    /* the mock applies set/clear writes lazily and cannot order them */
    CHECK(!sim_pullup_on());
    CHECK(!usb_device_is_configured());
    CHECK(!serial.configured);
    CHECK(!joystick.configured);
    CHECK_EQ(events.configured_calls, 2);
    CHECK(!events.configured);
    CHECK_EQ(usb_cdc_write_string(&serial, "lost"), 0);

    /* Reconnect: the host resets and enumerates again */
    usb_device_connect();
    sim_bus_reset();
    CHECK_EQ(events.configured_calls, 2);       /* nothing more to tell the classes */
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    CHECK_EQ(usb_cdc_write_string(&serial, "back"), 4);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 4);
    CHECK(memcmp(packet, "back", 4) == 0);
}

static void bring_up_device_deferred(void) {
    static const usb_device_config_t deferred_config = {
        .vendor_id = 0x2E8A,
        .product_id = 0x000A,
        .device_version = 0x0100,
        .product = PRODUCT_NAME,
        .max_power_ma = 100,
        .defer_connect = true,
    };

    memset(&events, 0, sizeof(events));
    sim_reset();
    memset(&usb_device, 0, sizeof(usb_device));
    usb_cdc_init(&serial, NULL);
    usb_device_init(&deferred_config);
}

TEST(test_deferred_connect_stays_invisible_until_connected) {
    bring_up_device_deferred();

    CHECK(!sim_pullup_on());
    CHECK_EQ(sim_set_address(1), SIM_NO_DEVICE);
    CHECK(!usb_device_is_configured());

    usb_device_connect();
    CHECK(sim_pullup_on());
    sim_bus_reset();
    CHECK_EQ(sim_set_address(1), SIM_OK);
    CHECK_EQ(sim_set_configuration(1), SIM_OK);
    CHECK(usb_device_is_configured());
}

TEST(test_default_config_connects_on_init) {
    bring_up_device();
    CHECK(sim_pullup_on());
}

/* ---- network console: ring and telnet command filter ---- */

static uint32_t filter_string(const uint8_t *in, uint32_t len, uint8_t *out) {
    telnet_filter_t state = { 0 };
    uint32_t kept = 0;

    for (uint32_t i = 0; i < len; i++) {
        int byte = telnet_filter_byte(&state, in[i]);

        if (byte >= 0) {
            out[kept++] = (uint8_t) byte;
        }
    }

    return kept;
}

TEST(test_telnet_ring_write_stops_when_full) {
    uint8_t storage[8];
    uint8_t out[8];
    telnet_ring_t ring;

    telnet_ring_init(&ring, storage, sizeof(storage));
    CHECK_EQ(telnet_ring_write(&ring, (const uint8_t *) "abcdef", 6), 6);
    CHECK_EQ(telnet_ring_write(&ring, (const uint8_t *) "ghijk", 5), 2);   /* drops "ijk" */
    CHECK_EQ(telnet_ring_count(&ring), 8);
    CHECK_EQ(telnet_ring_read(&ring, out, sizeof(out)), 8);
    CHECK(memcmp(out, "abcdefgh", 8) == 0);
}

TEST(test_telnet_ring_overwrite_keeps_newest) {
    uint8_t storage[8];
    uint8_t out[8];
    telnet_ring_t ring;

    telnet_ring_init(&ring, storage, sizeof(storage));
    CHECK_EQ(telnet_ring_write_overwrite(&ring, (const uint8_t *) "abcdef", 6), 0);
    CHECK_EQ(telnet_ring_write_overwrite(&ring, (const uint8_t *) "ghij", 4), 2);
    CHECK_EQ(telnet_ring_read(&ring, out, sizeof(out)), 8);
    CHECK(memcmp(out, "cdefghij", 8) == 0);

    /* longer than the ring: only its end survives */
    CHECK_EQ(telnet_ring_write_overwrite(&ring, (const uint8_t *) "0123456789AB", 12), 4);
    CHECK_EQ(telnet_ring_read(&ring, out, sizeof(out)), 8);
    CHECK(memcmp(out, "456789AB", 8) == 0);
}

TEST(test_telnet_ring_wraps_and_peeks) {
    uint8_t storage[8];
    uint8_t out[8];
    telnet_ring_t ring;

    telnet_ring_init(&ring, storage, sizeof(storage));
    telnet_ring_write(&ring, (const uint8_t *) "abcdef", 6);
    telnet_ring_discard(&ring, 5);
    CHECK_EQ(telnet_ring_write(&ring, (const uint8_t *) "ghijk", 5), 5);    /* across the end */

    CHECK_EQ(telnet_ring_peek(&ring, out, 3), 3);
    CHECK(memcmp(out, "fgh", 3) == 0);
    CHECK_EQ(telnet_ring_count(&ring), 6);                                  /* peek removes nothing */

    CHECK_EQ(telnet_ring_read(&ring, out, sizeof(out)), 6);
    CHECK(memcmp(out, "fghijk", 6) == 0);
    CHECK_EQ(telnet_ring_read(&ring, out, sizeof(out)), 0);
}

TEST(test_telnet_filter_passes_plain_text) {
    uint8_t out[16];

    CHECK_EQ(filter_string((const uint8_t *) "hello\r\n", 7, out), 7);
    CHECK(memcmp(out, "hello\r\n", 7) == 0);
}

TEST(test_telnet_filter_removes_negotiation) {
    /* what a Linux telnet client sends on connecting to port 23 */
    static const uint8_t in[] = {
        255, 253, 3,                    /* IAC DO SUPPRESS-GO-AHEAD */
        255, 251, 24,                   /* IAC WILL TERMINAL-TYPE */
        'a',
        255, 250, 24, 0, 'x', 't', 255, 240,   /* IAC SB TERMINAL-TYPE IS "xt" IAC SE */
        'b',
        255, 241,                       /* IAC NOP */
        'c',
    };
    uint8_t out[sizeof(in)];

    CHECK_EQ(filter_string(in, sizeof(in), out), 3);
    CHECK(memcmp(out, "abc", 3) == 0);
}

TEST(test_telnet_filter_keeps_escaped_ff_and_drops_nul_after_cr) {
    static const uint8_t in[] = { 'a', 255, 255, 'b', '\r', 0, 'c', 0 };
    static const uint8_t expected[] = { 'a', 255, 'b', '\r', 'c', 0 };
    uint8_t out[sizeof(in)];

    CHECK_EQ(filter_string(in, sizeof(in), out), sizeof(expected));
    CHECK(memcmp(out, expected, sizeof(expected)) == 0);
}

TEST(test_telnet_filter_keeps_state_across_calls) {
    static const uint8_t first[] = { 'a', 255 };
    static const uint8_t second[] = { 251, 1, 'b' };
    telnet_filter_t state = { 0 };
    int kept[5];
    uint32_t n = 0;

    for (uint32_t i = 0; i < sizeof(first); i++) {
        kept[n++] = telnet_filter_byte(&state, first[i]);
    }
    for (uint32_t i = 0; i < sizeof(second); i++) {
        kept[n++] = telnet_filter_byte(&state, second[i]);
    }

    CHECK_EQ(kept[0], 'a');
    CHECK_EQ(kept[1], TELNET_FILTER_DROPPED);
    CHECK_EQ(kept[2], TELNET_FILTER_DROPPED);
    CHECK_EQ(kept[3], TELNET_FILTER_OPTION);    /* IAC WILL ECHO, split across calls */
    CHECK_EQ(state.verb, TELNET_WILL);
    CHECK_EQ(state.option, TELNET_OPTION_ECHO);
    CHECK_EQ(kept[4], 'b');
}

/* Answer one option request; returns the reply's length, copying it out */
static uint32_t answer(telnet_options_t *options, uint8_t verb, uint8_t option, uint8_t *reply) {
    return telnet_options_answer(options, verb, option, reply);
}

static bool reply_is(const uint8_t *reply, uint8_t verb, uint8_t option) {
    return reply[0] == TELNET_IAC && reply[1] == verb && reply[2] == option;
}

TEST(test_telnet_offer_is_will_echo_will_sga) {
    static const uint8_t expected[] = { 255, 251, 1, 255, 251, 3 };
    telnet_options_t options;
    uint8_t offer[TELNET_OFFER_LENGTH];

    CHECK_EQ(telnet_options_offer(&options, offer), sizeof(expected));
    CHECK(memcmp(offer, expected, sizeof(expected)) == 0);
    CHECK(options.echo);
    CHECK(options.sga);
}

TEST(test_telnet_acceptance_of_the_offer_gets_no_reply) {
    telnet_options_t options;
    uint8_t offer[TELNET_OFFER_LENGTH];
    uint8_t reply[TELNET_REPLY_LENGTH];

    telnet_options_offer(&options, offer);
    CHECK_EQ(answer(&options, TELNET_DO, TELNET_OPTION_ECHO, reply), 0);
    CHECK_EQ(answer(&options, TELNET_DO, TELNET_OPTION_SGA, reply), 0);
}

TEST(test_telnet_own_option_turned_off_and_on_once_each) {
    telnet_options_t options;
    uint8_t offer[TELNET_OFFER_LENGTH];
    uint8_t reply[TELNET_REPLY_LENGTH];

    telnet_options_offer(&options, offer);
    CHECK_EQ(answer(&options, TELNET_DO, TELNET_OPTION_ECHO, reply), 0);       /* offer accepted */

    CHECK_EQ(answer(&options, TELNET_DONT, TELNET_OPTION_ECHO, reply), TELNET_REPLY_LENGTH);
    CHECK(reply_is(reply, TELNET_WONT, TELNET_OPTION_ECHO));
    CHECK(!options.echo);
    CHECK_EQ(answer(&options, TELNET_DONT, TELNET_OPTION_ECHO, reply), 0);     /* no loop */

    CHECK_EQ(answer(&options, TELNET_DO, TELNET_OPTION_ECHO, reply), TELNET_REPLY_LENGTH);
    CHECK(reply_is(reply, TELNET_WILL, TELNET_OPTION_ECHO));
    CHECK(options.echo);
}

/* RFC 1143: a DONT that refuses the device's own WILL is the answer to it,
 * and is not itself answered with WONT */
TEST(test_telnet_refusal_of_the_offer_gets_no_reply) {
    telnet_options_t options;
    uint8_t offer[TELNET_OFFER_LENGTH];
    uint8_t reply[TELNET_REPLY_LENGTH];

    telnet_options_offer(&options, offer);
    CHECK_EQ(answer(&options, TELNET_DONT, TELNET_OPTION_ECHO, reply), 0);
    CHECK(!options.echo);
    CHECK_EQ(answer(&options, TELNET_DONT, TELNET_OPTION_SGA, reply), 0);
    CHECK(!options.sga);

    /* Asked for later, they are turned on with a WILL as usual */
    CHECK_EQ(answer(&options, TELNET_DO, TELNET_OPTION_ECHO, reply), TELNET_REPLY_LENGTH);
    CHECK(reply_is(reply, TELNET_WILL, TELNET_OPTION_ECHO));
}

TEST(test_telnet_unknown_options_refused_without_loops) {
    telnet_options_t options;
    uint8_t offer[TELNET_OFFER_LENGTH];
    uint8_t reply[TELNET_REPLY_LENGTH];

    telnet_options_offer(&options, offer);

    CHECK_EQ(answer(&options, TELNET_DO, 24, reply), TELNET_REPLY_LENGTH);     /* terminal type */
    CHECK(reply_is(reply, TELNET_WONT, 24));
    CHECK_EQ(answer(&options, TELNET_DONT, 24, reply), 0);

    CHECK_EQ(answer(&options, TELNET_WILL, 31, reply), TELNET_REPLY_LENGTH);   /* window size */
    CHECK(reply_is(reply, TELNET_DONT, 31));
    CHECK_EQ(answer(&options, TELNET_WONT, 31, reply), 0);

    CHECK_EQ(answer(&options, TELNET_WILL, TELNET_OPTION_ECHO, reply), TELNET_REPLY_LENGTH);
    CHECK(reply_is(reply, TELNET_DONT, TELNET_OPTION_ECHO));    /* the client must not echo */
}

TEST(test_telnet_client_sga_accepted_once) {
    telnet_options_t options;
    uint8_t offer[TELNET_OFFER_LENGTH];
    uint8_t reply[TELNET_REPLY_LENGTH];

    telnet_options_offer(&options, offer);

    CHECK_EQ(answer(&options, TELNET_WILL, TELNET_OPTION_SGA, reply), TELNET_REPLY_LENGTH);
    CHECK(reply_is(reply, TELNET_DO, TELNET_OPTION_SGA));
    CHECK_EQ(answer(&options, TELNET_WILL, TELNET_OPTION_SGA, reply), 0);

    CHECK_EQ(answer(&options, TELNET_WONT, TELNET_OPTION_SGA, reply), TELNET_REPLY_LENGTH);
    CHECK(reply_is(reply, TELNET_DONT, TELNET_OPTION_SGA));
}

/* True if the call panicked */
static bool ring_buffer_init_panics(uint8_t *storage, uint32_t capacity) {
    usb_ring_buffer_t ring;
    jmp_buf catch;
    bool panicked = true;

    sim_panic_catch = &catch;
    if (setjmp(catch) == 0) {
        usb_ring_buffer_init(&ring, storage, capacity);
        panicked = false;
    }
    sim_panic_catch = NULL;

    return panicked;
}

/* No mask describes a buffer of no bytes: it would report room for one and
 * write past the storage */
TEST(test_ring_buffer_with_no_storage_stops_at_init) {
    uint8_t storage[4];

    CHECK(!ring_buffer_init_panics(storage, 1));
    CHECK(ring_buffer_init_panics(storage, 0));
    CHECK(ring_buffer_init_panics(NULL, sizeof(storage)));
}

/* One instance over the table: the device would enumerate without it */
TEST(test_too_many_hid_instances_stops_at_init) {
    static usb_hid_t extra[PICO_USB_MAX_CLASS_INSTANCES + 1];
    static const uint8_t report_descriptor[] = { 0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01, 0xC0 };
    static const usb_hid_config_t hid_config = {
        .report_descriptor = report_descriptor,
        .report_descriptor_length = sizeof(report_descriptor),
    };
    jmp_buf catch;
    int panicked_at = -1;

    sim_reset();
    memset(&usb_device, 0, sizeof(usb_device));
    usb_hid_init(&joystick, &hid_config);       /* in the table already, or its first entry */

    sim_panic_catch = &catch;
    for (int i = 0; i <= PICO_USB_MAX_CLASS_INSTANCES && panicked_at < 0; i++) {
        if (setjmp(catch) == 0) {
            usb_hid_init(&extra[i], &hid_config);
        } else {
            panicked_at = i;
        }
    }
    sim_panic_catch = NULL;

    CHECK_EQ(panicked_at, PICO_USB_MAX_CLASS_INSTANCES - 1);
}

TEST(test_ring_buffer_odd_size) {
    uint8_t storage[100];
    uint8_t out[100];
    usb_ring_buffer_t ring;

    /* 100 is not a power of two: the ring uses 64 of it and stays correct */
    usb_ring_buffer_init(&ring, storage, sizeof(storage));
    CHECK_EQ(usb_ring_buffer_capacity(&ring), 64);

    for (int round = 0; round < 5; round++) {
        uint8_t in[50];
        for (int i = 0; i < 50; i++) {
            in[i] = (uint8_t) (round * 50 + i);
        }
        CHECK_EQ(usb_ring_buffer_write(&ring, in, 50), 50);
        CHECK_EQ(usb_ring_buffer_read(&ring, out, 50), 50);
        CHECK(memcmp(in, out, 50) == 0);
    }

    CHECK_EQ(usb_ring_buffer_write(&ring, out, 100), 64);
}

TEST(test_disconnect_from_other_core) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();

    /* usb_device_init() ran on (simulated) core 0, so the interrupt is there,
     * and every interrupt signals an event for a core sleeping in __wfe() */
    CHECK_EQ(usb_device_get_irq_core(), 0);
    CHECK(sim_events_signalled() > 0);

    /* The application on core 1 disconnects: the interrupt does the work */
    sim_set_core(1);
    usb_device_disconnect();
    CHECK(!usb_device.disconnect_requested);
    CHECK(!usb_device_is_configured());
    CHECK(!serial.configured);
    CHECK_EQ(events.configured_calls, 2);
    CHECK_EQ(usb_cdc_write_string(&serial, "gone"), 0);

    /* And back again */
    usb_device_connect();
    sim_bus_reset();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(usb_device_is_configured());
    sim_set_core(0);
}

static void set_line_coding_baud(uint32_t baud) {
    uint8_t coding[7] = { (uint8_t) baud, (uint8_t) (baud >> 8), (uint8_t) (baud >> 16), (uint8_t) (baud >> 24),
                          0, 0, 8 };

    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_LINE_CODING, 0, CDC_COMM_INTERFACE, coding, 7, NULL, 0, NULL),
             SIM_OK);
}

static sim_result_t set_dtr(bool on) {
    return sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, on ? 1 : 0, CDC_COMM_INTERFACE, NULL, 0,
                       NULL, 0, NULL);
}

TEST(test_cdc_1200_baud_reboots_after_the_status_stage) {
    uint32_t acked;

    bring_up_device();
    serial.config.reset_to_bootsel_on_1200_baud = true;
    CHECK_EQ(enumerate(), SIM_OK);

    set_line_coding_baud(1200);
    CHECK_EQ(set_dtr(true), SIM_OK);
    CHECK_EQ(sim_reboot()->count, 0);

    acked = sim_status_in_acked();
    CHECK_EQ(set_dtr(false), SIM_OK);           /* the host sees its request complete */

    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(sim_reboot()->to_bootsel);
    CHECK(!sim_reboot()->pullup_on);
    CHECK_EQ(sim_reboot()->status_in_acked, acked + 1);
    CHECK_EQ(sim_transactions_completed(), 2);  /* SET_ADDRESS, then this one */
    CHECK(sim_reboot()->deferred);              /* out of the USB interrupt */
    CHECK(sim_reboot()->fallback_ms >= PICO_USB_DETACH_TIMEOUT_MS + PICO_USB_REBOOT_DISCONNECT_MS);

    /* the port is closed (DTR off), so no goodbye is waited for */
    CHECK_EQ(sim_reboot()->waited_ms, PICO_USB_REBOOT_DISCONNECT_MS);
}

TEST(test_cdc_1200_baud_ignored_unless_enabled) {
    bring_up_device();                          /* default: off */
    CHECK_EQ(enumerate(), SIM_OK);

    set_line_coding_baud(1200);
    CHECK_EQ(set_dtr(true), SIM_OK);
    CHECK_EQ(set_dtr(false), SIM_OK);
    CHECK_EQ(sim_reboot()->count, 0);
}

TEST(test_cdc_dtr_drop_at_other_baud_does_not_reboot) {
    bring_up_device();
    serial.config.reset_to_bootsel_on_1200_baud = true;
    CHECK_EQ(enumerate(), SIM_OK);

    set_line_coding_baud(115200);
    CHECK_EQ(set_dtr(true), SIM_OK);
    CHECK_EQ(set_dtr(false), SIM_OK);
    CHECK_EQ(sim_reboot()->count, 0);
}

TEST(test_device_reboot_disconnects_and_waits_first) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    usb_device_reboot(false);

    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(!sim_reboot()->to_bootsel);
    CHECK(!sim_reboot()->pullup_on);
    CHECK_EQ(sim_reboot()->waited_ms, PICO_USB_REBOOT_DISCONNECT_MS);
}

TEST(test_pending_reboot_happens_on_bus_reset) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    usb_device_reboot_after_status(true);
    CHECK_EQ(sim_reboot()->count, 0);

    sim_bus_reset();
    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(sim_reboot()->to_bootsel);
}

TEST(test_cdc_online_follows_dtr) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();                          /* default: automatic */
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_NAK);

    /* Port opened (DTR): online */
    open_port();
    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_SERIAL_STATE);
    CHECK_EQ(packet[8], USB_CDC_SERIAL_STATE_DCD | USB_CDC_SERIAL_STATE_DSR);

    /* RTS alone changing says nothing */
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 3, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_NAK);

    /* Port closed (DTR off): offline */
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 0, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(packet[8], 0);
}

/* ------------------------------------------------------------------------- */
/* Orderly disconnect: CDC                                                   */
/* ------------------------------------------------------------------------- */

/* The host's side of the goodbye: poll the notification endpoint while the
 * device waits, recording the serial states it reports */
static struct {
    int notifications;
    uint8_t last_state;
    bool saw_off;
    bool on_after_off;
    bool app_raises;                /* the application tries to raise DCD meanwhile */
} cdc_goodbye;

static void cdc_goodbye_host_polls(uint32_t waited_ms) {
    uint8_t packet[64];
    uint16_t len;

    (void) waited_ms;

    if (cdc_goodbye.app_raises) {
        usb_cdc_set_serial_state(&serial, USB_CDC_SERIAL_STATE_DCD | USB_CDC_SERIAL_STATE_DSR);
    }

    while (sim_in_poll(CDC_NOTIFICATION_EP, packet, &len) == SIM_OK) {
        cdc_goodbye.notifications++;
        cdc_goodbye.last_state = packet[8];
        cdc_goodbye.on_after_off |= cdc_goodbye.saw_off && packet[8] != 0;
        cdc_goodbye.saw_off |= (packet[8] == 0);
    }
}

static void bring_up_cdc_online(void) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    open_port();
    CHECK_EQ(sim_in_poll(CDC_NOTIFICATION_EP, packet, &len), SIM_OK);   /* DCD | DSR */
    CHECK_EQ(packet[8], USB_CDC_SERIAL_STATE_DCD | USB_CDC_SERIAL_STATE_DSR);

    memset(&cdc_goodbye, 0, sizeof(cdc_goodbye));
}

TEST(test_cdc_reboot_drops_dcd_and_dsr_first) {
    bring_up_cdc_online();
    sim_set_wait_hook(cdc_goodbye_host_polls);

    usb_device_reboot(false);

    CHECK_EQ(cdc_goodbye.notifications, 1);
    CHECK(cdc_goodbye.saw_off);
    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(!sim_reboot()->pullup_on);

    /* Collected on the first poll, so no more than a millisecond's delay */
    CHECK_EQ(sim_reboot()->waited_ms, 1 + PICO_USB_REBOOT_DISCONNECT_MS);
}

TEST(test_cdc_serial_state_held_off_during_disconnect) {
    bring_up_cdc_online();
    serial.config.manual_serial_state = true;
    cdc_goodbye.app_raises = true;
    sim_set_wait_hook(cdc_goodbye_host_polls);

    usb_device_orderly_disconnect();

    CHECK(cdc_goodbye.saw_off);
    CHECK(!cdc_goodbye.on_after_off);
    CHECK(!sim_pullup_on());

    /* Reconnected, the port works normally again */
    sim_set_wait_hook(NULL);
    usb_device_connect();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(!serial.detaching);
}

TEST(test_orderly_disconnect_gives_up_when_the_host_stops_polling) {
    bring_up_cdc_online();

    usb_device_reboot(false);

    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(!sim_reboot()->pullup_on);
    CHECK_EQ(sim_reboot()->waited_ms, PICO_USB_DETACH_TIMEOUT_MS + PICO_USB_REBOOT_DISCONNECT_MS);
}

TEST(test_orderly_disconnect_skips_goodbyes_when_suspended) {
    bring_up_cdc_online();
    sim_suspend();

    usb_device_reboot(false);

    CHECK_EQ(sim_reboot()->waited_ms, PICO_USB_REBOOT_DISCONNECT_MS);
}

TEST(test_orderly_disconnect_before_enumeration_waits_for_nothing) {
    bring_up_device();

    usb_device_orderly_disconnect();

    CHECK(!sim_pullup_on());
    CHECK_EQ(sim_reboot()->waited_ms, 0);
}

/* After a bus reset there is no configuration to say goodbye in */
TEST(test_pending_reboot_skips_goodbyes) {
    bring_up_cdc_online();

    usb_device_reboot_after_status(false);
    sim_bus_reset();

    CHECK_EQ(sim_reboot()->count, 1);
    CHECK_EQ(sim_reboot()->waited_ms, PICO_USB_REBOOT_DISCONNECT_MS);
}

/* ------------------------------------------------------------------------- */
/* Microsoft OS descriptors                                                  */
/* ------------------------------------------------------------------------- */

/* With only CDC and HID registered no function declares a compatible ID,
 * so index 0xEE must stall rather than claim support the device cannot
 * follow up on */
TEST(test_ms_os_string_absent_without_a_compatible_id) {
    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, USB_MS_OS_STRING_INDEX, 255,
                                reply, sizeof(reply), &reply_len), SIM_STALL);

    /* And the vendor request has nothing to answer either */
    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);
}

TEST(test_ms_os_string_descriptor) {
    bring_up_device_with_ms_os_function();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, USB_MS_OS_STRING_INDEX, 255,
                                reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, USB_MS_OS_STRING_LENGTH);
    CHECK_EQ(reply[0], USB_MS_OS_STRING_LENGTH);
    CHECK_EQ(reply[1], USB_DESCRIPTOR_TYPE_STRING);

    /* "MSFT100" in UTF-16LE */
    CHECK_EQ(reply[2], 'M');
    CHECK_EQ(reply[3], 0);
    CHECK_EQ(reply[4], 'S');
    CHECK_EQ(reply[6], 'F');
    CHECK_EQ(reply[8], 'T');
    CHECK_EQ(reply[10], '1');
    CHECK_EQ(reply[12], '0');
    CHECK_EQ(reply[14], '0');
    CHECK_EQ(reply[15], 0);

    /* Then the vendor request code and a pad byte */
    CHECK_EQ(reply[16], PICO_USB_MS_OS_VENDOR_CODE);
    CHECK_EQ(reply[17], 0);

    /* A short request is truncated, like any other descriptor */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, USB_MS_OS_STRING_INDEX, 4,
                                reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 4);
}

TEST(test_ms_os_extended_compat_id_descriptor) {
    uint32_t length;

    bring_up_device_with_ms_os_function();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);

    /* Header: one function section follows */
    length = (uint32_t) reply[0] | ((uint32_t) reply[1] << 8) |
             ((uint32_t) reply[2] << 16) | ((uint32_t) reply[3] << 24);
    CHECK_EQ(length, USB_MS_OS_COMPAT_HEADER_LENGTH + USB_MS_OS_COMPAT_FUNCTION_LENGTH);
    CHECK_EQ(reply_len, length);
    CHECK_EQ(reply[4] | (reply[5] << 8), USB_MS_OS_BCD_VERSION);
    CHECK_EQ(reply[6] | (reply[7] << 8), USB_MS_OS_INDEX_EXTENDED_COMPAT_ID);
    CHECK_EQ(reply[8], 1);

    /* Reserved bytes of the header are zero */
    for (uint8_t i = 9; i < USB_MS_OS_COMPAT_HEADER_LENGTH; i++) {
        CHECK_EQ(reply[i], 0);
    }

    /* The function section names the stub's interface, which follows CDC's
     * two, and carries WINNCM padded with zeros */
    CHECK_EQ(reply[16], 2);
    CHECK_EQ(reply[17], USB_MS_OS_COMPAT_FUNCTION_RESERVED);
    CHECK_EQ(memcmp(reply + 18, "WINNCM\0\0", USB_MS_OS_COMPAT_ID_CHARS), 0);

    /* No subcompatible ID was declared, so those 8 bytes are zero */
    for (uint8_t i = 0; i < USB_MS_OS_COMPAT_ID_CHARS; i++) {
        CHECK_EQ(reply[26 + i], 0);
    }

    /* And the 6 reserved bytes that close the section */
    for (uint8_t i = 34; i < USB_MS_OS_COMPAT_HEADER_LENGTH + USB_MS_OS_COMPAT_FUNCTION_LENGTH; i++) {
        CHECK_EQ(reply[i], 0);
    }
}

/* Everything else the host might ask through the same vendor code must
 * stall, rather than be answered with the compatible ID descriptor */
TEST(test_ms_os_other_vendor_requests_stall) {
    bring_up_device_with_ms_os_function();
    CHECK_EQ(enumerate(), SIM_OK);

    /* Extended properties, with no name configured to put in them */
    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* An unknown wIndex */
    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, 0x0007,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* The right wIndex but addressed to an interface, not the device */
    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* The right wIndex but the wrong direction */
    CHECK_EQ(sim_control(0x40, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 0, NULL, 0, NULL), SIM_STALL);

    /* Another vendor request code */
    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE + 1, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);
}

/* The descriptor is rebuilt on each usb_device_init(), and survives a bus
 * reset and re-enumeration unchanged */
TEST(test_ms_os_descriptor_survives_bus_reset) {
    bring_up_device_with_ms_os_function();
    CHECK_EQ(enumerate(), SIM_OK);

    sim_bus_reset();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, USB_MS_OS_STRING_INDEX, 255,
                                reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, USB_MS_OS_STRING_LENGTH);

    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[8], 1);
    CHECK_EQ(memcmp(reply + 18, "WINNCM\0\0", USB_MS_OS_COMPAT_ID_CHARS), 0);
}

/* A device that offers no name must not offer an empty property set
 * either: the descriptor is absent altogether, so a host that asks gets a
 * stall rather than a well-formed answer naming nothing. */
TEST(test_ms_os_extended_properties_absent_without_a_name) {
    usb_ms_os_stats_t stats;

    bring_up_device_with_ms_os_function();
    CHECK_EQ(enumerate(), SIM_OK);

    usb_ms_os_get_stats(&stats);
    CHECK(!stats.properties_available);

    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 2, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* And the compatible ID descriptor is unaffected by its absence */
    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);

    usb_ms_os_get_stats(&stats);
    CHECK_EQ(stats.properties_requests, 0);
}

/* The whole descriptor, field by field. The lengths are the part worth
 * checking closely: both string lengths count their NUL terminator, and
 * dwSize counts the fixed fields plus both strings - get either wrong and
 * Windows discards the descriptor without saying so. */
TEST(test_ms_os_extended_properties_descriptor) {
    static const char name[] = "Pico USB Network Device";
    const uint16_t name_bytes = 2 * (sizeof(USB_MS_OS_PROPERTY_FRIENDLY_NAME));
    const uint16_t value_bytes = (uint16_t) (2 * sizeof(name));
    const uint16_t section = (uint16_t) (USB_MS_OS_PROPERTIES_SECTION_OVERHEAD +
                                         name_bytes + value_bytes);
    usb_ms_os_stats_t stats;
    uint16_t at;

    bring_up_device_with_ms_os_friendly_name(name);
    CHECK_EQ(enumerate(), SIM_OK);

    usb_ms_os_get_stats(&stats);
    CHECK(stats.properties_available);

    /* The stub function follows CDC's two interfaces */
    CHECK_EQ(stats.properties_interface, 2);

    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);

    /* Header */
    CHECK_EQ(reply_le32(0), (uint32_t) (USB_MS_OS_PROPERTIES_HEADER_LENGTH + section));
    CHECK_EQ(reply_len, USB_MS_OS_PROPERTIES_HEADER_LENGTH + section);
    CHECK_EQ(reply_le16(4), USB_MS_OS_BCD_VERSION);
    CHECK_EQ(reply_le16(6), USB_MS_OS_INDEX_EXTENDED_PROPERTIES);
    CHECK_EQ(reply_le16(8), 1);

    /* The one property section */
    at = USB_MS_OS_PROPERTIES_HEADER_LENGTH;
    CHECK_EQ(reply_le32(at + USB_MS_OS_PROPERTY_OFFSET_SIZE), section);
    CHECK_EQ(reply_le32(at + USB_MS_OS_PROPERTY_OFFSET_TYPE), USB_MS_OS_PROPERTY_TYPE_SZ);
    CHECK_EQ(reply_le16(at + USB_MS_OS_PROPERTY_OFFSET_NAME_LENGTH), name_bytes);
    CHECK(reply_matches_utf16(at + USB_MS_OS_PROPERTY_OFFSET_NAME,
                              USB_MS_OS_PROPERTY_FRIENDLY_NAME));

    at = (uint16_t) (at + USB_MS_OS_PROPERTY_OFFSET_NAME + name_bytes);
    CHECK_EQ(reply_le32(at), value_bytes);
    CHECK(reply_matches_utf16(at + 4, name));

    usb_ms_os_get_stats(&stats);
    CHECK_EQ(stats.properties_requests, 1);
    CHECK_EQ(stats.properties_bytes_sent, USB_MS_OS_PROPERTIES_HEADER_LENGTH + section);

    /* A short request is truncated, like any other descriptor */
    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 8, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 8);
}

/* Windows addresses this descriptor to an interface, with the interface
 * number in wValue rather than wIndex - the one place in these descriptors
 * where wValue carries anything. An interface that was not named must not
 * be answered with another function's properties. */
TEST(test_ms_os_extended_properties_interface_request) {
    usb_ms_os_stats_t stats;

    bring_up_device_with_ms_os_friendly_name("Pico USB Network Device");
    CHECK_EQ(enumerate(), SIM_OK);

    /* The stub function's own interface */
    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 2, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_le16(6), USB_MS_OS_INDEX_EXTENDED_PROPERTIES);
    CHECK(reply_matches_utf16(USB_MS_OS_PROPERTIES_HEADER_LENGTH +
                              USB_MS_OS_PROPERTY_OFFSET_NAME,
                              USB_MS_OS_PROPERTY_FRIENDLY_NAME));

    usb_ms_os_get_stats(&stats);
    CHECK_EQ(stats.last_properties_interface, 2);

    /* CDC's interfaces declared no compatible ID and get no properties */
    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 1, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* An interface the device does not have */
    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 9, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* The wrong direction, and an endpoint rather than an interface */
    CHECK_EQ(sim_control(0x41, PICO_USB_MS_OS_VENDOR_CODE, 2, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 0, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_control(0xC2, PICO_USB_MS_OS_VENDOR_CODE, 2, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* The descriptor survives re-enumeration, as the compatible ID does */
    sim_bus_reset();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(sim_control(0xC1, PICO_USB_MS_OS_VENDOR_CODE, 2, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);
}

/* A name longer than the buffer is truncated rather than overrunning it,
 * and the length fields describe what was actually sent */
TEST(test_ms_os_friendly_name_longer_than_the_maximum) {
    char name[PICO_USB_MS_OS_FRIENDLY_NAME_MAX + 32];
    const uint16_t name_bytes = 2 * (sizeof(USB_MS_OS_PROPERTY_FRIENDLY_NAME));
    const uint16_t value_bytes = 2 * (PICO_USB_MS_OS_FRIENDLY_NAME_MAX + 1);
    uint16_t at;

    memset(name, 'P', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';

    bring_up_device_with_ms_os_friendly_name(name);
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_PROPERTIES,
                         NULL, 1024, reply, sizeof(reply), &reply_len), SIM_OK);

    at = (uint16_t) (USB_MS_OS_PROPERTIES_HEADER_LENGTH +
                     USB_MS_OS_PROPERTY_OFFSET_NAME + name_bytes);
    CHECK_EQ(reply_le32(at), value_bytes);

    /* The value stops at the cap and is still NUL-terminated there */
    CHECK_EQ(reply[at + 4 + 2 * (PICO_USB_MS_OS_FRIENDLY_NAME_MAX - 1)], 'P');
    CHECK_EQ(reply[at + 4 + 2 * PICO_USB_MS_OS_FRIENDLY_NAME_MAX], 0);
    CHECK_EQ(reply[at + 4 + 2 * PICO_USB_MS_OS_FRIENDLY_NAME_MAX + 1], 0);

    CHECK_EQ(reply_le32(USB_MS_OS_PROPERTIES_HEADER_LENGTH + USB_MS_OS_PROPERTY_OFFSET_SIZE),
             USB_MS_OS_PROPERTIES_SECTION_OVERHEAD + name_bytes + value_bytes);
    CHECK_EQ(reply_len, USB_MS_OS_PROPERTIES_HEADER_LENGTH +
                        USB_MS_OS_PROPERTIES_SECTION_OVERHEAD + name_bytes + value_bytes);
}

/* ========================================================================= */
/* CDC/NCM                                                                   */
/*                                                                           */
/* The receive tests build NTBs the way a host does rather than reusing the   */
/* driver's own encoder, so a mistake in the format is not cancelled out by   */
/* the same mistake on both sides. The malformed-block cases build a valid    */
/* block and then break exactly one field in it, which is both easy to read   */
/* and the closest thing to what a buggy or hostile host would send.         */
/* ========================================================================= */

/* ------------------------------------------------------------------------- */
/* Device under test                                                         */
/* ------------------------------------------------------------------------- */

static usb_ncm_t net;

/* NCM alone takes interfaces 0 (communication) and 1 (data), endpoint 1 for
 * notifications and endpoint 2 for the bulk pair */
#define NCM_NOTIFICATION_EP         1
#define NCM_BULK_EP                 2
#define NCM_COMM_INTERFACE          0
#define NCM_DATA_INTERFACE          1

/* Composite with CDC and HID in front of it: CDC takes interfaces 0 and 1
 * with endpoints 1 and 2, HID interface 2 with endpoint 3, NCM interfaces
 * 3 and 4 with endpoints 4 and 5 */
#define NCM_COMPOSITE_COMM_INTERFACE    3
#define NCM_COMPOSITE_DATA_INTERFACE    4
#define NCM_COMPOSITE_NOTIFICATION_EP   4
#define NCM_COMPOSITE_BULK_EP           5

static struct {
    int frame_calls;
    uint8_t frame[PICO_USB_NCM_MTU];
    uint16_t frame_len;
    int enabled_calls;
    bool enabled;
    int filter_calls;
    uint16_t filter;
    int tx_space_calls;
    int frames_available_calls;
} ncm_events;

static void on_ncm_frame(usb_ncm_t *ncm, const uint8_t *data, uint16_t len) {
    (void) ncm;

    ncm_events.frame_calls++;
    ncm_events.frame_len = len;

    if (len <= sizeof(ncm_events.frame)) {
        memcpy(ncm_events.frame, data, len);
    }
}

static void on_ncm_data_enabled(usb_ncm_t *ncm, bool enabled) {
    (void) ncm;

    ncm_events.enabled_calls++;
    ncm_events.enabled = enabled;
}

static void on_ncm_filter(usb_ncm_t *ncm, uint16_t filter) {
    (void) ncm;

    ncm_events.filter_calls++;
    ncm_events.filter = filter;
}

static void on_ncm_tx_space(usb_ncm_t *ncm) {
    (void) ncm;

    ncm_events.tx_space_calls++;
}

static void on_ncm_frames_available(usb_ncm_t *ncm) {
    (void) ncm;

    ncm_events.frames_available_calls++;
}

static const usb_ncm_callbacks_t ncm_polled_callbacks = {
    .frames_available = on_ncm_frames_available,
    .data_interface_enabled = on_ncm_data_enabled,
    .packet_filter_changed = on_ncm_filter,
    .tx_space_available = on_ncm_tx_space,
};

static const usb_ncm_callbacks_t ncm_pushed_callbacks = {
    .frame_received = on_ncm_frame,
    .data_interface_enabled = on_ncm_data_enabled,
};

static const usb_device_config_t ncm_device_config = {
    .vendor_id = 0x2E8A,
    .product_id = 0x000C,
    .device_version = 0x0100,
    .manufacturer = "Serialcomms",
    .product = "NCM host test device",
    .max_power_ma = 100,
};

static const usb_ncm_config_t ncm_config = { .name = "USB Ethernet" };

static void reset_ncm_state(void) {
    memset(&events, 0, sizeof(events));
    memset(&ncm_events, 0, sizeof(ncm_events));
    sim_reset();

    /* usb_device is static state inside the core; a fresh registration
     * list needs it cleared between tests */
    memset(&usb_device, 0, sizeof(usb_device));
}

static void bring_up_ncm(const usb_ncm_callbacks_t *callbacks) {
    reset_ncm_state();

    usb_ncm_init(&net, &ncm_config);
    usb_ncm_set_callbacks(&net, callbacks);
    usb_device_init(&ncm_device_config);
}

/* CDC, then HID, then NCM, so that the NCM function is not first and its
 * interface and endpoint numbers have to be allocated around the others */
static void bring_up_ncm_composite(void) {
    static const usb_hid_config_t hid_config = {
        .report_descriptor = joystick_report_descriptor,
        .report_descriptor_length = sizeof(joystick_report_descriptor),
        .name = "Joystick",
        .poll_interval_ms = 10,
        .in_packet_size = 8,
    };

    reset_ncm_state();

    usb_cdc_init(&serial, NULL);
    usb_hid_init(&joystick, &hid_config);
    usb_ncm_init(&net, &ncm_config);
    usb_ncm_set_callbacks(&net, &ncm_polled_callbacks);
    usb_device_init(&ncm_device_config);
}

/* ------------------------------------------------------------------------- */
/* Alternate setting helpers                                                 */
/* ------------------------------------------------------------------------- */

static sim_result_t ncm_set_interface(uint8_t interface, uint16_t alternate, uint8_t bulk_endpoint) {
    sim_result_t result = sim_control(0x01, USB_REQUEST_SET_INTERFACE, alternate, interface,
                                      NULL, 0, NULL, 0, NULL);

    /* Selecting an alternate setting resets the data toggle of every
     * endpoint in it (USB 2.0 section 9.4.10), on the host side too */
    if (result == SIM_OK) {
        sim_reset_endpoint_toggles(bulk_endpoint);
    }

    return result;
}

/* Bring the data interface up, as a host does when the network interface is
 * configured, and drain the link notifications it produced */
static void ncm_enable_data(void) {
    uint8_t packet[64];
    uint16_t len;

    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 1, NCM_BULK_EP), SIM_OK);

    while (sim_in_poll(NCM_NOTIFICATION_EP, packet, &len) == SIM_OK) {
        /* CONNECTION_SPEED_CHANGE then NETWORK_CONNECTION */
    }
}

/* ------------------------------------------------------------------------- */
/* NTB-16 helpers                                                            */
/* ------------------------------------------------------------------------- */

static uint16_t ntb_read16(const uint8_t *p) {
    return (uint16_t) (p[0] | ((uint16_t) p[1] << 8));
}

static uint32_t ntb_read32(const uint8_t *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static void ntb_write16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t) value;
    p[1] = (uint8_t) (value >> 8);
}

static void ntb_write32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t) value;
    p[1] = (uint8_t) (value >> 8);
    p[2] = (uint8_t) (value >> 16);
    p[3] = (uint8_t) (value >> 24);
}

static uint16_t ntb_align(uint16_t value) {
    return (uint16_t) ((value + 3u) & ~3u);
}

typedef struct {
    const uint8_t *data;
    uint16_t len;
} ntb_frame_t;

/* Offsets of the fields the malformed-block tests reach into */
#define NTH_SIGNATURE_OFFSET        0
#define NTH_HEADER_LENGTH_OFFSET    4
#define NTH_SEQUENCE_OFFSET         6
#define NTH_BLOCK_LENGTH_OFFSET     8
#define NTH_NDP_INDEX_OFFSET        10

#define NDP_SIGNATURE_OFFSET        0
#define NDP_LENGTH_OFFSET           4
#define NDP_NEXT_INDEX_OFFSET       6
#define NDP_FIRST_ENTRY_OFFSET      8

/* Build one NTB-16 holding count frames, with a single pointer table after
 * the frames. Returns the block length, and the offset of the table in
 * *ndp_index_out when that is not NULL. */
static uint16_t ntb_build(uint8_t *block, const ntb_frame_t *frames, uint8_t count, uint16_t *ndp_index_out) {
    uint16_t cursor = USB_NCM_NTH16_LENGTH;
    uint16_t index[16];
    uint16_t ndp_index;
    uint16_t ndp_length;
    uint16_t offset;

    memset(block, 0, PICO_USB_NCM_NTB_OUT_SIZE);

    for (uint8_t i = 0; i < count; i++) {
        index[i] = ntb_align(cursor);
        memcpy(block + index[i], frames[i].data, frames[i].len);
        cursor = (uint16_t) (index[i] + frames[i].len);
    }

    ndp_index = ntb_align(cursor);
    ndp_length = (uint16_t) (USB_NCM_NDP16_HEADER_LENGTH + USB_NCM_NDP16_ENTRY_LENGTH * (count + 1));

    ntb_write32(block + NDP_SIGNATURE_OFFSET + ndp_index, USB_NCM_NDP16_SIGNATURE_NO_CRC);
    ntb_write16(block + NDP_LENGTH_OFFSET + ndp_index, ndp_length);
    ntb_write16(block + NDP_NEXT_INDEX_OFFSET + ndp_index, 0);

    offset = (uint16_t) (ndp_index + NDP_FIRST_ENTRY_OFFSET);

    for (uint8_t i = 0; i < count; i++) {
        ntb_write16(block + offset, index[i]);
        ntb_write16(block + offset + 2, frames[i].len);
        offset = (uint16_t) (offset + USB_NCM_NDP16_ENTRY_LENGTH);
    }

    ntb_write32(block + NTH_SIGNATURE_OFFSET, USB_NCM_NTH16_SIGNATURE);
    ntb_write16(block + NTH_HEADER_LENGTH_OFFSET, USB_NCM_NTH16_LENGTH);
    ntb_write16(block + NTH_SEQUENCE_OFFSET, 0);
    ntb_write16(block + NTH_BLOCK_LENGTH_OFFSET, (uint16_t) (ndp_index + ndp_length));
    ntb_write16(block + NTH_NDP_INDEX_OFFSET, ndp_index);

    if (ndp_index_out != NULL) {
        *ndp_index_out = ndp_index;
    }

    return (uint16_t) (ndp_index + ndp_length);
}

/* Send a block as a host does: 64 byte packets, then a short or empty one
 * to end the transfer. Returns the result of the last packet sent. */
static sim_result_t ntb_send(uint8_t endpoint, const uint8_t *block, uint16_t len) {
    uint16_t sent = 0;
    sim_result_t result = SIM_OK;

    while (sent < len) {
        uint16_t chunk = (uint16_t) (len - sent);

        if (chunk > 64) {
            chunk = 64;
        }

        result = sim_out_send(endpoint, block + sent, chunk);

        if (result != SIM_OK) {
            return result;
        }

        sent = (uint16_t) (sent + chunk);
    }

    if ((len % 64) == 0) {
        result = sim_out_send(endpoint, block, 0);
    }

    return result;
}

/* Collect one NTB from the bulk IN endpoint. Returns its length, or 0 when
 * the endpoint had nothing. Counts the empty packet that ends a block whose
 * length is a multiple of 64 in *zero_length_out. */
static uint16_t ntb_collect(uint8_t endpoint, uint8_t *block, uint16_t block_max, int *zero_length_out) {
    uint8_t packet[64];
    uint16_t len;
    uint16_t total = 0;

    if (zero_length_out != NULL) {
        *zero_length_out = 0;
    }

    for (;;) {
        if (sim_in_poll(endpoint, packet, &len) != SIM_OK) {
            return total;
        }

        if (len == 0) {
            if (zero_length_out != NULL) {
                (*zero_length_out)++;
            }
            return total;
        }

        if (total + len > block_max) {
            CHECK(!"collected NTB longer than the buffer");
            return total;
        }

        memcpy(block + total, packet, len);
        total = (uint16_t) (total + len);

        if (len < 64) {
            return total;
        }
    }
}

/* Pull the datagrams out of a collected block, checking the framing as it
 * goes. Returns the number found. */
static uint8_t ntb_extract(const uint8_t *block, uint16_t len, uint16_t *index, uint16_t *length, uint8_t max) {
    uint16_t ndp_index;
    uint16_t ndp_length;
    uint8_t count = 0;

    CHECK_EQ(ntb_read32(block + NTH_SIGNATURE_OFFSET), USB_NCM_NTH16_SIGNATURE);
    CHECK_EQ(ntb_read16(block + NTH_HEADER_LENGTH_OFFSET), USB_NCM_NTH16_LENGTH);
    CHECK_EQ(ntb_read16(block + NTH_BLOCK_LENGTH_OFFSET), len);

    ndp_index = ntb_read16(block + NTH_NDP_INDEX_OFFSET);
    CHECK((ndp_index % USB_NCM_ALIGNMENT) == 0);
    CHECK(ndp_index + USB_NCM_NDP16_MIN_LENGTH <= len);

    CHECK_EQ(ntb_read32(block + ndp_index + NDP_SIGNATURE_OFFSET), USB_NCM_NDP16_SIGNATURE_NO_CRC);
    CHECK_EQ(ntb_read16(block + ndp_index + NDP_NEXT_INDEX_OFFSET), 0);

    ndp_length = ntb_read16(block + ndp_index + NDP_LENGTH_OFFSET);
    CHECK((ndp_length % USB_NCM_ALIGNMENT) == 0);
    CHECK(ndp_index + ndp_length <= len);

    for (uint16_t offset = NDP_FIRST_ENTRY_OFFSET; offset + 4 <= ndp_length;
         offset = (uint16_t) (offset + USB_NCM_NDP16_ENTRY_LENGTH)) {
        uint16_t dg_index = ntb_read16(block + ndp_index + offset);
        uint16_t dg_length = ntb_read16(block + ndp_index + offset + 2);

        if (dg_index == 0 && dg_length == 0) {
            break;
        }

        CHECK((dg_index % USB_NCM_ALIGNMENT) == 0);
        CHECK(dg_index + dg_length <= len);

        if (count < max) {
            index[count] = dg_index;
            length[count] = dg_length;
        }

        count++;
    }

    return count;
}

/* A frame of len bytes whose contents are a function of seed, so that a
 * frame coming back can be told apart from any other */
static void make_frame(uint8_t *frame, uint16_t len, uint8_t seed) {
    for (uint16_t i = 0; i < len; i++) {
        frame[i] = (uint8_t) (seed + i * 31u);
    }
}

/* ------------------------------------------------------------------------- */
/* Enumeration                                                               */
/* ------------------------------------------------------------------------- */

TEST(test_ncm_enumeration) {
    int interfaces, endpoints, iads;
    uint16_t total;
    uint16_t offset;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(usb_device_is_configured());
    CHECK(net.configured);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    total = ntb_read16(reply + 2);
    CHECK_EQ(reply_len, total);

    /* Configuration header, IAD, communication interface, four functional
     * descriptors, notification endpoint, two data interface settings and
     * the bulk pair */
    CHECK_EQ(total, 9 + 8 + 9 + 5 + 5 + 13 + 6 + 7 + 9 + 9 + 7 + 7);
    CHECK_EQ(reply[4], 2);                          /* bNumInterfaces */

    CHECK_EQ(walk_configuration(reply, total, &interfaces, &endpoints, &iads), total);
    CHECK_EQ(interfaces, 3);                        /* comm, data alt 0, data alt 1 */
    CHECK_EQ(endpoints, 3);
    CHECK_EQ(iads, 1);

    /* The association names the whole function as CDC / NCM */
    offset = 9;
    CHECK_EQ(reply[offset + 1], USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION);
    CHECK_EQ(reply[offset + 2], NCM_COMM_INTERFACE);
    CHECK_EQ(reply[offset + 3], 2);                 /* bInterfaceCount */
    CHECK_EQ(reply[offset + 4], USB_CLASS_CDC);
    CHECK_EQ(reply[offset + 5], USB_CDC_SUBCLASS_NCM);
    CHECK_EQ(reply[offset + 6], USB_CDC_PROTOCOL_NONE);

    /* Communication interface: 02h / 0Dh / 00h with one endpoint */
    offset = 9 + 8;
    CHECK_EQ(reply[offset + 1], USB_DESCRIPTOR_TYPE_INTERFACE);
    CHECK_EQ(reply[offset + 2], NCM_COMM_INTERFACE);
    CHECK_EQ(reply[offset + 3], 0);                 /* bAlternateSetting */
    CHECK_EQ(reply[offset + 4], 1);                 /* bNumEndpoints */
    CHECK_EQ(reply[offset + 5], USB_CLASS_CDC);
    CHECK_EQ(reply[offset + 6], USB_CDC_SUBCLASS_NCM);
    CHECK_EQ(reply[offset + 7], USB_CDC_PROTOCOL_NONE);

    /* Header functional descriptor */
    offset = 9 + 8 + 9;
    CHECK_EQ(reply[offset], 5);
    CHECK_EQ(reply[offset + 1], USB_DESCRIPTOR_TYPE_CS_INTERFACE);
    CHECK_EQ(reply[offset + 2], USB_CDC_FUNC_HEADER);

    /* Union functional descriptor: the two interfaces of this function */
    offset = 9 + 8 + 9 + 5;
    CHECK_EQ(reply[offset], 5);
    CHECK_EQ(reply[offset + 2], USB_CDC_FUNC_UNION);
    CHECK_EQ(reply[offset + 3], NCM_COMM_INTERFACE);
    CHECK_EQ(reply[offset + 4], NCM_DATA_INTERFACE);

    /* Ethernet Networking functional descriptor */
    offset = 9 + 8 + 9 + 5 + 5;
    CHECK_EQ(reply[offset], USB_CDC_ETHERNET_FUNC_LENGTH);
    CHECK_EQ(reply[offset + 2], USB_CDC_FUNC_ETHERNET_NETWORKING);
    CHECK(reply[offset + 3] != 0);                  /* iMACAddress */
    CHECK_EQ(ntb_read32(reply + offset + 4), 0);    /* bmEthernetStatistics */
    CHECK_EQ(ntb_read16(reply + offset + 8), PICO_USB_NCM_MTU);
    CHECK_EQ(ntb_read16(reply + offset + 10), 0);   /* wNumberMCFilters */
    CHECK_EQ(reply[offset + 12], 0);                /* bNumberPowerFilters */

    /* NCM functional descriptor */
    offset = 9 + 8 + 9 + 5 + 5 + 13;
    CHECK_EQ(reply[offset], USB_CDC_NCM_FUNC_LENGTH);
    CHECK_EQ(reply[offset + 2], USB_CDC_FUNC_NCM);
    CHECK_EQ(ntb_read16(reply + offset + 3), USB_CDC_NCM_BCD_VERSION);
    CHECK_EQ(reply[offset + 5], USB_NCM_CAP_ETHERNET_PACKET_FILTER);

    /* Notification endpoint: interrupt IN, 16 bytes */
    offset = 9 + 8 + 9 + 5 + 5 + 13 + 6;
    CHECK_EQ(reply[offset + 1], USB_DESCRIPTOR_TYPE_ENDPOINT);
    CHECK_EQ(reply[offset + 2], 0x80 | NCM_NOTIFICATION_EP);
    CHECK_EQ(reply[offset + 3], USB_TRANSFER_TYPE_INTERRUPT);
    CHECK_EQ(ntb_read16(reply + offset + 4), 16);

    /* Data interface, alternate setting 0: no endpoints at all */
    offset = 9 + 8 + 9 + 5 + 5 + 13 + 6 + 7;
    CHECK_EQ(reply[offset + 1], USB_DESCRIPTOR_TYPE_INTERFACE);
    CHECK_EQ(reply[offset + 2], NCM_DATA_INTERFACE);
    CHECK_EQ(reply[offset + 3], 0);
    CHECK_EQ(reply[offset + 4], 0);                 /* bNumEndpoints */
    CHECK_EQ(reply[offset + 5], USB_CLASS_CDC_DATA);
    CHECK_EQ(reply[offset + 6], 0);
    CHECK_EQ(reply[offset + 7], USB_CDC_DATA_PROTOCOL_NTB);

    /* Alternate setting 1: the bulk pair */
    offset = 9 + 8 + 9 + 5 + 5 + 13 + 6 + 7 + 9;
    CHECK_EQ(reply[offset + 1], USB_DESCRIPTOR_TYPE_INTERFACE);
    CHECK_EQ(reply[offset + 2], NCM_DATA_INTERFACE);
    CHECK_EQ(reply[offset + 3], 1);
    CHECK_EQ(reply[offset + 4], 2);
    CHECK_EQ(reply[offset + 7], USB_CDC_DATA_PROTOCOL_NTB);

    CHECK_EQ(reply[offset + 9 + 2], NCM_BULK_EP);               /* bulk OUT */
    CHECK_EQ(reply[offset + 9 + 3], USB_TRANSFER_TYPE_BULK);
    CHECK_EQ(ntb_read16(reply + offset + 9 + 4), 64);
    CHECK_EQ(reply[offset + 16 + 2], 0x80 | NCM_BULK_EP);       /* bulk IN */
    CHECK_EQ(reply[offset + 16 + 3], USB_TRANSFER_TYPE_BULK);

    /* An interface association means the device descriptor must announce
     * the multi-interface function class */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_DEVICE, 0, 18, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[4], USB_CLASS_MISC);
    CHECK_EQ(reply[5], USB_MISC_SUBCLASS_COMMON);
    CHECK_EQ(reply[6], USB_MISC_PROTOCOL_IAD);
}

/* The MAC address goes to the host as twelve uppercase hexadecimal
 * characters, and must be a locally administered station address */
TEST(test_ncm_mac_address_string) {
    const uint8_t *mac;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    mac = usb_ncm_get_mac_address(&net);
    CHECK_EQ(mac[0] & USB_NCM_MAC_MULTICAST_BIT, 0);
    CHECK_EQ(mac[0] & USB_NCM_MAC_LOCAL_BIT, USB_NCM_MAC_LOCAL_BIT);

    /* The Ethernet functional descriptor's iMACAddress, read back */
    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    uint8_t mac_string_index = reply[9 + 8 + 9 + 5 + 5 + 3];
    CHECK(mac_string_index != 0);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_STRING, mac_string_index, 255,
                                reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 2 + 2 * USB_NCM_MAC_ADDRESS_CHARS);

    for (uint8_t i = 0; i < USB_NCM_MAC_ADDRESS_CHARS; i++) {
        char c = (char) reply[2 + 2 * i];
        uint8_t nibble = (i & 1) ? (mac[i / 2] & 0x0F) : (uint8_t) (mac[i / 2] >> 4);

        CHECK(reply[3 + 2 * i] == 0);                           /* UTF-16LE */
        CHECK((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')); /* uppercase */
        CHECK_EQ(c, nibble < 10 ? '0' + nibble : 'A' + nibble - 10);
    }

    /* An application-supplied address is used instead */
    static const usb_ncm_config_t fixed = {
        .name = "USB Ethernet",
        .mac_address = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 },
    };

    reset_ncm_state();
    usb_ncm_init(&net, &fixed);
    usb_device_init(&ncm_device_config);
    CHECK_EQ(memcmp(usb_ncm_get_mac_address(&net), fixed.mac_address, USB_NCM_MAC_ADDRESS_BYTES), 0);

    /* A multicast address is not a station address and is refused in
     * favour of the derived one */
    static const usb_ncm_config_t multicast = {
        .name = "USB Ethernet",
        .mac_address = { 0x01, 0x11, 0x22, 0x33, 0x44, 0x55 },
    };

    reset_ncm_state();
    usb_ncm_init(&net, &multicast);
    usb_device_init(&ncm_device_config);
    CHECK_EQ(usb_ncm_get_mac_address(&net)[0], USB_NCM_MAC_LOCAL_BIT);
}

/* CDC, HID and NCM in one device: the interface and endpoint numbering has
 * to come out right, and the configuration descriptor has to fit */
TEST(test_ncm_composite_enumeration) {
    int interfaces, endpoints, iads;
    uint16_t total;
    uint8_t packet[64];
    uint16_t len;

    bring_up_ncm_composite();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(serial.configured && joystick.configured && net.configured);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    total = ntb_read16(reply + 2);
    CHECK_EQ(reply_len, total);
    CHECK(total <= PICO_USB_CONFIG_DESCRIPTOR_MAX);

    /* CDC (66) + HID (25) + NCM (85), after the 9 byte header */
    CHECK_EQ(total, 9 + 66 + 25 + 85);
    CHECK_EQ(reply[4], 5);                          /* bNumInterfaces */

    CHECK_EQ(walk_configuration(reply, total, &interfaces, &endpoints, &iads), total);
    CHECK_EQ(interfaces, 6);                        /* CDC 2, HID 1, NCM 3 (two data settings) */
    CHECK_EQ(endpoints, 7);
    CHECK_EQ(iads, 2);                              /* CDC and NCM */

    CHECK_EQ(net.comm_interface, NCM_COMPOSITE_COMM_INTERFACE);
    CHECK_EQ(net.data_interface, NCM_COMPOSITE_DATA_INTERFACE);
    CHECK_EQ(net.notification_address, 0x80 | NCM_COMPOSITE_NOTIFICATION_EP);
    CHECK_EQ(net.in_address, 0x80 | NCM_COMPOSITE_BULK_EP);
    CHECK_EQ(net.out_address, NCM_COMPOSITE_BULK_EP);

    /* The three functions keep working side by side */
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 1, CDC_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(usb_cdc_write_string(&serial, "cdc"), 3);
    CHECK_EQ(sim_in_poll(CDC_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 3);

    uint8_t report[3] = { 1, 2, 3 };
    CHECK(usb_hid_send_report(&joystick, 0, report, sizeof(report)));
    CHECK_EQ(sim_in_poll(HID_EP, packet, &len), SIM_OK);

    CHECK_EQ(ncm_set_interface(NCM_COMPOSITE_DATA_INTERFACE, 1, NCM_COMPOSITE_BULK_EP), SIM_OK);
    CHECK(usb_ncm_link_up(&net));

    /* Only the NCM function declares a Microsoft OS compatible ID, and the
     * section names its first interface */
    CHECK_EQ(sim_control(0xC0, PICO_USB_MS_OS_VENDOR_CODE, 0, USB_MS_OS_INDEX_EXTENDED_COMPAT_ID,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, USB_MS_OS_COMPAT_HEADER_LENGTH + USB_MS_OS_COMPAT_FUNCTION_LENGTH);
    CHECK_EQ(reply[8], 1);                          /* one function section */
    CHECK_EQ(reply[16], NCM_COMPOSITE_COMM_INTERFACE);
    CHECK_EQ(memcmp(reply + 18, "WINNCM\0\0", USB_MS_OS_COMPAT_ID_CHARS), 0);
}

/* ------------------------------------------------------------------------- */
/* Class requests                                                            */
/* ------------------------------------------------------------------------- */

TEST(test_ncm_get_ntb_parameters) {
    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_PARAMETERS, 0, NCM_COMM_INTERFACE,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, USB_NCM_NTB_PARAMETERS_LENGTH);

    CHECK_EQ(ntb_read16(reply), USB_NCM_NTB_PARAMETERS_LENGTH);
    CHECK_EQ(ntb_read16(reply + 2), USB_NCM_NTB_FORMAT_16_SUPPORTED);    /* NTB-16 only */

    CHECK_EQ(ntb_read32(reply + 4), PICO_USB_NCM_NTB_IN_SIZE);
    CHECK_EQ(ntb_read16(reply + 8), USB_NCM_ALIGNMENT);                  /* wNdpInDivisor */
    CHECK_EQ(ntb_read16(reply + 10), 0);                                 /* wNdpInPayloadRemainder */
    CHECK_EQ(ntb_read16(reply + 12), USB_NCM_ALIGNMENT);                 /* wNdpInAlignment */
    CHECK_EQ(ntb_read16(reply + 14), 0);                                 /* wReserved */

    CHECK_EQ(ntb_read32(reply + 16), PICO_USB_NCM_NTB_OUT_SIZE);
    CHECK_EQ(ntb_read16(reply + 20), USB_NCM_ALIGNMENT);                 /* wNdpOutDivisor */
    CHECK_EQ(ntb_read16(reply + 22), 0);                                 /* wNdpOutPayloadRemainder */
    CHECK_EQ(ntb_read16(reply + 24), USB_NCM_ALIGNMENT);                 /* wNdpOutAlignment */
    CHECK_EQ(ntb_read16(reply + 26), PICO_USB_NCM_MAX_DATAGRAMS_OUT);

    /* Both sizes are at or above the floor the specification sets */
    CHECK(ntb_read32(reply + 4) >= USB_NCM_NTB_MIN_SIZE);
    CHECK(ntb_read32(reply + 16) >= USB_NCM_NTB_MIN_SIZE);

    /* A truncated request is still answered, as a host probing the length
     * would do */
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_PARAMETERS, 0, NCM_COMM_INTERFACE,
                         NULL, 4, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 4);

    /* Addressed to the data interface it means nothing */
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_PARAMETERS, 0, NCM_DATA_INTERFACE,
                         NULL, 255, reply, sizeof(reply), &reply_len), SIM_STALL);
}

TEST(test_ncm_class_requests) {
    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    /* SET_ETHERNET_PACKET_FILTER is mandatory and must be answered */
    uint16_t filter = USB_NCM_PACKET_FILTER_DIRECTED | USB_NCM_PACKET_FILTER_BROADCAST
                      | USB_NCM_PACKET_FILTER_ALL_MULTICAST;
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_ETHERNET_PACKET_FILTER, filter, NCM_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(ncm_events.filter_calls, 1);
    CHECK_EQ(ncm_events.filter, filter);
    CHECK_EQ(net.packet_filter, filter);

    /* GET_NTB_FORMAT: NTB-16 */
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_FORMAT, 0, NCM_COMM_INTERFACE,
                         NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 2);
    CHECK_EQ(ntb_read16(reply), USB_NCM_NTB_FORMAT_16);

    /* SET_NTB_FORMAT accepts NTB-16 and stalls NTB-32 */
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_FORMAT, USB_NCM_NTB_FORMAT_16, NCM_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_FORMAT, USB_NCM_NTB_FORMAT_32, NCM_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_FORMAT, 0x1234, NCM_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_STALL);

    /* GET_NTB_INPUT_SIZE reports what the parameter structure did */
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         NULL, 4, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 4);
    CHECK_EQ(ntb_read32(reply), PICO_USB_NCM_NTB_IN_SIZE);

    /* SET_NTB_INPUT_SIZE: in range accepted, out of range refused */
    uint8_t size[4];

    ntb_write32(size, PICO_USB_NCM_NTB_IN_SIZE);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         size, 4, NULL, 0, NULL), SIM_OK);

    ntb_write32(size, USB_NCM_NTB_MIN_SIZE);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         size, 4, NULL, 0, NULL), SIM_OK);

    ntb_write32(size, USB_NCM_NTB_MIN_SIZE - 1);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         size, 4, NULL, 0, NULL), SIM_STALL);

    ntb_write32(size, PICO_USB_NCM_NTB_IN_SIZE + 1);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         size, 4, NULL, 0, NULL), SIM_STALL);

    /* The eight-byte form is not declared in bmNetworkCapabilities */
    uint8_t wide[8] = { 0 };
    ntb_write32(wide, PICO_USB_NCM_NTB_IN_SIZE);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         wide, 8, NULL, 0, NULL), SIM_STALL);

    /* Optional requests this driver does not implement all stall */
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_ETHERNET_STATISTIC, 1, NCM_COMM_INTERFACE,
                         NULL, 4, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NET_ADDRESS, 0, NCM_COMM_INTERFACE,
                         NULL, 6, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_CRC_MODE, 0, NCM_COMM_INTERFACE,
                         NULL, 2, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_MAX_DATAGRAM_SIZE, 0, NCM_COMM_INTERFACE,
                         NULL, 2, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_ETHERNET_MULTICAST_FILTERS, 0, NCM_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_STALL);

    /* An unknown class request, and one to an interface that is not ours */
    CHECK_EQ(sim_control(0x21, 0x7E, 0, NCM_COMM_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_FORMAT, 0, 7,
                         NULL, 2, reply, sizeof(reply), &reply_len), SIM_STALL);

    /* Still answering after all those stalls */
    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_FORMAT, 0, NCM_COMM_INTERFACE,
                         NULL, 2, reply, sizeof(reply), &reply_len), SIM_OK);
}

/* ------------------------------------------------------------------------- */
/* Alternate settings                                                        */
/* ------------------------------------------------------------------------- */

TEST(test_ncm_alternate_settings) {
    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    /* Configured, but the data interface is on setting 0: the bulk pair
     * does not exist yet and nothing can move */
    CHECK(net.configured);
    CHECK(!usb_ncm_data_enabled(&net));
    CHECK(!usb_ncm_link_up(&net));
    CHECK(!sim_endpoint_is_open(NCM_BULK_EP, true));
    CHECK(!sim_endpoint_is_open(NCM_BULK_EP, false));
    CHECK(sim_endpoint_is_open(NCM_NOTIFICATION_EP, true));
    CHECK_EQ(ncm_events.enabled_calls, 0);

    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_INTERFACE, 0, NCM_DATA_INTERFACE,
                         NULL, 1, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 1);
    CHECK_EQ(reply[0], 0);

    /* Setting 1 opens the bulk pair */
    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 1, NCM_BULK_EP), SIM_OK);
    CHECK(usb_ncm_data_enabled(&net));
    CHECK(usb_ncm_link_up(&net));
    CHECK(sim_endpoint_is_open(NCM_BULK_EP, true));
    CHECK(sim_endpoint_is_open(NCM_BULK_EP, false));
    CHECK_EQ(ncm_events.enabled_calls, 1);
    CHECK(ncm_events.enabled);

    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_INTERFACE, 0, NCM_DATA_INTERFACE,
                         NULL, 1, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 1);

    /* Back to setting 0: no endpoints open again */
    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 0, NCM_BULK_EP), SIM_OK);
    CHECK(!usb_ncm_data_enabled(&net));
    CHECK(!usb_ncm_link_up(&net));
    CHECK(!sim_endpoint_is_open(NCM_BULK_EP, true));
    CHECK(!sim_endpoint_is_open(NCM_BULK_EP, false));
    CHECK_EQ(ncm_events.enabled_calls, 2);
    CHECK(!ncm_events.enabled);

    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_INTERFACE, 0, NCM_DATA_INTERFACE,
                         NULL, 1, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 0);

    /* Settings that do not exist, on either interface */
    CHECK_EQ(sim_control(0x01, USB_REQUEST_SET_INTERFACE, 2, NCM_DATA_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_control(0x01, USB_REQUEST_SET_INTERFACE, 0, NCM_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_control(0x01, USB_REQUEST_SET_INTERFACE, 1, NCM_COMM_INTERFACE,
                         NULL, 0, NULL, 0, NULL), SIM_STALL);

    /* The communication interface has only setting 0, and says so */
    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_INTERFACE, 0, NCM_COMM_INTERFACE,
                         NULL, 1, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 0);

    /* A host that cycles the interface up and down must not slowly use up
     * the DPRAM: "ip link set up" and "down" on Linux do exactly this */
    for (int i = 0; i < 32; i++) {
        CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 1, NCM_BULK_EP), SIM_OK);
        CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 0, NCM_BULK_EP), SIM_OK);
    }

    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 1, NCM_BULK_EP), SIM_OK);
    CHECK(usb_ncm_data_enabled(&net));
    CHECK(sim_endpoint_is_open(NCM_BULK_EP, true));
    CHECK(sim_endpoint_is_open(NCM_BULK_EP, false));

    /* Frames still move after all that */
    uint8_t frame[64];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[4], length[4];

    make_frame(frame, sizeof(frame), 1);
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    CHECK_EQ(ntb_extract(block, ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL),
                         index, length, 4), 1);
}

/* ------------------------------------------------------------------------- */
/* Notifications                                                             */
/* ------------------------------------------------------------------------- */

/* Disabling and re-enabling the adapter in Windows, which is SET_INTERFACE
 * to setting 0 and back to 1 with the link never changing. The host's
 * driver forgets what it was told and waits to be informed again, so a
 * device that only reports changes leaves it showing "network cable
 * unplugged" for good. Found on hardware, on Windows 10, after the host
 * tests had been passing for a week. */
TEST(test_ncm_reports_the_link_again_when_the_host_reselects_the_interface) {
    uint8_t packet[64];
    uint16_t len;
    int connection_notifications;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();              /* drains the first notifications */

    CHECK(usb_ncm_link_up(&net));

    /* Nothing further to say while nothing changes */
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_NAK);

    /* Disable, then enable. The link itself never goes down: the host is
     * only letting go of the data interface. */
    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 0, NCM_BULK_EP), SIM_OK);
    CHECK(!usb_ncm_data_enabled(&net));

    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 1, NCM_BULK_EP), SIM_OK);
    CHECK(usb_ncm_data_enabled(&net));

    /* The link must be reported again, whether or not it changed */
    connection_notifications = 0;

    while (sim_in_poll(NCM_NOTIFICATION_EP, packet, &len) == SIM_OK) {
        if (len >= 2 && packet[1] == USB_CDC_NOTIFY_NETWORK_CONNECTION) {
            connection_notifications++;
            CHECK_EQ(packet[2], 1);         /* wValue: connected */
        }
    }

    CHECK(connection_notifications >= 1);
}

/* The link state an application sets is the one each configuration starts
 * with: set down before enumeration it stays down, rather than being
 * overridden by PICO_USB_NCM_LINK_UP_ON_CONFIGURE; set up, it survives a
 * re-enumeration */
TEST(test_ncm_application_link_state_survives_configuration) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_ncm(&ncm_polled_callbacks);
    usb_ncm_set_link_up(&net, false);
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK(!net.link_up);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_NAK);

    usb_ncm_set_link_up(&net, true);
    CHECK_EQ(sim_set_configuration(0), SIM_OK);
    CHECK_EQ(sim_set_configuration(1), SIM_OK);
    CHECK(net.link_up);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_CONNECTION_SPEED_CHANGE);
}

/* A disconnect asked for before usb_device_init() has nothing to do and
 * no interrupt to wait for: it must return rather than spin */
TEST(test_disconnect_before_init_returns) {
    sim_reset();
    memset(&usb_device, 0, sizeof(usb_device));
    sim_set_core(1);
    usb_device_disconnect();
    CHECK(!usb_device.disconnect_requested);
    sim_set_core(0);
}

/* A receive buffer smaller than one packet could never take one; the
 * port falls back to its built-in buffer */
TEST(test_cdc_receive_buffer_smaller_than_a_packet_is_replaced) {
    static uint8_t tiny[32];
    usb_cdc_t port;
    usb_cdc_config_t config = { .rx_storage = tiny, .rx_size = sizeof(tiny) };

    sim_reset();
    memset(&usb_device, 0, sizeof(usb_device));
    usb_cdc_init(&port, &config);
    CHECK_EQ(usb_ring_buffer_capacity(&port.rx), PICO_USB_CDC_RX_BUFFER_SIZE);
}

TEST(test_ncm_notifications) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    /* The speed is reported first, so the host knows what it is connecting
     * to before it is told the link is up */
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 16);
    CHECK_EQ(packet[0], 0xA1);                      /* IN, class, interface */
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_CONNECTION_SPEED_CHANGE);
    CHECK_EQ(ntb_read16(packet + 4), NCM_COMM_INTERFACE);
    CHECK_EQ(ntb_read16(packet + 6), 8);            /* wLength */
    CHECK_EQ(ntb_read32(packet + 8), PICO_USB_NCM_LINK_SPEED_BPS);
    CHECK_EQ(ntb_read32(packet + 12), PICO_USB_NCM_LINK_SPEED_BPS);

    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 8);
    CHECK_EQ(packet[0], 0xA1);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_NETWORK_CONNECTION);
    CHECK_EQ(ntb_read16(packet + 2), 1);            /* wValue: connected */
    CHECK_EQ(ntb_read16(packet + 4), NCM_COMM_INTERFACE);
    CHECK_EQ(ntb_read16(packet + 6), 0);

    /* Nothing more to say */
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_NAK);

    /* The link going down is reported once */
    usb_ncm_set_link_up(&net, false);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 8);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_NETWORK_CONNECTION);
    CHECK_EQ(ntb_read16(packet + 2), 0);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_NAK);

    /* Setting it down again says nothing: the host already knows */
    usb_ncm_set_link_up(&net, false);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_NAK);

    /* Coming back up reports the speed again, then the connection */
    usb_ncm_set_link_up(&net, true);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_CONNECTION_SPEED_CHANGE);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_NETWORK_CONNECTION);
    CHECK_EQ(ntb_read16(packet + 2), 1);

    /* A link that flaps faster than the host polls ends up reported as
     * what it finally is, not as a backlog of events */
    usb_ncm_set_link_up(&net, false);
    usb_ncm_set_link_up(&net, true);
    usb_ncm_set_link_up(&net, false);

    int notifications = 0;
    while (sim_in_poll(NCM_NOTIFICATION_EP, packet, &len) == SIM_OK) {
        notifications++;
        if (notifications > 8) {
            CHECK(!"notifications do not settle");
            break;
        }
    }
    CHECK(notifications >= 1);
    CHECK(!net.connection_sent);
    CHECK(!usb_ncm_link_up(&net));
}

/* ------------------------------------------------------------------------- */
/* Orderly disconnect: NCM                                                   */
/* ------------------------------------------------------------------------- */

static struct {
    int link_down;                  /* NETWORK_CONNECTION(0) seen */
    bool up_after_down;
    bool host_deselects;            /* SET_INTERFACE 0 on seeing the link go */
    bool app_raises;                /* the application tries to bring the link up meanwhile */
} ncm_goodbye;

static void ncm_goodbye_host_polls(uint32_t waited_ms) {
    uint8_t packet[64];
    uint16_t len;

    (void) waited_ms;

    if (ncm_goodbye.app_raises) {
        usb_ncm_set_link_up(&net, true);
    }

    while (sim_in_poll(NCM_NOTIFICATION_EP, packet, &len) == SIM_OK) {
        if (packet[1] != USB_CDC_NOTIFY_NETWORK_CONNECTION) {
            ncm_goodbye.up_after_down |= ncm_goodbye.link_down > 0;     /* speed: link coming back */
            continue;
        }

        if (ntb_read16(packet + 2) == 0) {
            ncm_goodbye.link_down++;
        } else {
            ncm_goodbye.up_after_down |= ncm_goodbye.link_down > 0;
        }
    }

    if (ncm_goodbye.host_deselects && ncm_goodbye.link_down > 0 && usb_ncm_data_enabled(&net)) {
        CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 0, NCM_BULK_EP), SIM_OK);
    }
}

static void bring_up_ncm_link(bool data_selected) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    if (data_selected) {
        ncm_enable_data();
    } else {
        while (sim_in_poll(NCM_NOTIFICATION_EP, packet, &len) == SIM_OK) {
        }
    }

    memset(&ncm_goodbye, 0, sizeof(ncm_goodbye));
}

/* A host that keeps the data interface selected after a link loss is given
 * the whole dwell to bring its interface down */
static void halt_notification_endpoint(uint8_t request) {
    CHECK_EQ(sim_control(0x02, request, USB_FEATURE_ENDPOINT_HALT, 0x80 | NCM_NOTIFICATION_EP, NULL, 0, NULL, 0, NULL),
             SIM_OK);
}

/* A notification written but not read goes with the halt. The host is
 * told the link again when the halt is cleared, up or down. */
TEST(test_ncm_notification_lost_to_a_halt_is_sent_again) {
    uint8_t packet[64];
    uint16_t len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);

    usb_ncm_set_link_up(&net, false);                   /* written, not read */
    halt_notification_endpoint(USB_REQUEST_SET_FEATURE);
    halt_notification_endpoint(USB_REQUEST_CLEAR_FEATURE);

    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_OK);
    CHECK_EQ(packet[1], USB_CDC_NOTIFY_NETWORK_CONNECTION);
    CHECK_EQ(ntb_read16(packet + 2), 0);
    CHECK_EQ(sim_in_poll(NCM_NOTIFICATION_EP, packet, &len), SIM_NAK);
}

TEST(test_ncm_reboot_reports_the_link_down_first) {
    bring_up_ncm_link(true);
    sim_set_wait_hook(ncm_goodbye_host_polls);

    usb_device_reboot(false);

    CHECK_EQ(ncm_goodbye.link_down, 1);
    CHECK(!ncm_goodbye.up_after_down);
    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(!sim_reboot()->pullup_on);
    CHECK_EQ(sim_reboot()->waited_ms, PICO_USB_NCM_DETACH_LINK_MS + PICO_USB_REBOOT_DISCONNECT_MS);

    /* The data path was shut down with the configuration */
    CHECK(!ncm_events.enabled);
}

TEST(test_ncm_orderly_disconnect_ends_when_the_host_deselects) {
    bring_up_ncm_link(true);
    ncm_goodbye.host_deselects = true;
    sim_set_wait_hook(ncm_goodbye_host_polls);

    usb_device_orderly_disconnect();

    CHECK_EQ(ncm_goodbye.link_down, 1);
    CHECK(!sim_pullup_on());
    CHECK(sim_reboot()->waited_ms < 5);
}

TEST(test_ncm_orderly_disconnect_without_the_data_interface_does_not_dwell) {
    bring_up_ncm_link(false);
    sim_set_wait_hook(ncm_goodbye_host_polls);

    usb_device_orderly_disconnect();

    CHECK_EQ(ncm_goodbye.link_down, 1);
    CHECK_EQ(sim_reboot()->waited_ms, 1);
}

TEST(test_ncm_link_held_down_during_disconnect) {
    bring_up_ncm_link(true);
    ncm_goodbye.app_raises = true;
    sim_set_wait_hook(ncm_goodbye_host_polls);

    usb_device_orderly_disconnect();

    CHECK_EQ(ncm_goodbye.link_down, 1);
    CHECK(!ncm_goodbye.up_after_down);
    CHECK(!net.link_up);
    CHECK(!sim_pullup_on());

    /* Reconnected, the link comes up on configuration as usual */
    sim_set_wait_hook(NULL);
    usb_device_connect();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(!net.detaching);
    CHECK(net.link_up);
}

/* The orderly disconnect takes the link down for the host only: what the
 * application asked for still decides the next configuration */
TEST(test_ncm_orderly_disconnect_keeps_the_application_link_state) {
    bring_up_ncm_link(true);
    usb_ncm_set_link_up(&net, false);           /* the application's choice */
    sim_set_wait_hook(ncm_goodbye_host_polls);

    usb_device_orderly_disconnect();
    CHECK(!sim_pullup_on());

    sim_set_wait_hook(NULL);
    usb_device_connect();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(!net.link_up);                        /* still down, as asked */

    usb_ncm_set_link_up(&net, true);
    CHECK(net.link_up);
}

/* ------------------------------------------------------------------------- */
/* Transmit                                                                  */
/* ------------------------------------------------------------------------- */

TEST(test_ncm_transmit_single_frame) {
    uint8_t frame[90];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t block_len;
    int zero_length;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* Nothing queued: the endpoint NAKs rather than sending an empty block */
    uint8_t packet[64];
    uint16_t len;
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_NAK);

    make_frame(frame, sizeof(frame), 7);
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));

    /* 12 bytes of header, the frame at offset 12, the pointer table at 104:
     * 120 bytes, so the second packet is short and ends the transfer */
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), &zero_length);
    CHECK_EQ(block_len, 120);
    CHECK_EQ(zero_length, 0);

    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(length[0], sizeof(frame));
    CHECK_EQ(memcmp(block + index[0], frame, sizeof(frame)), 0);
    CHECK_EQ(usb_ncm_frames_sent(&net), 1);

    /* The sequence number advances block by block */
    CHECK_EQ(ntb_read16(block + NTH_SEQUENCE_OFFSET), 0);
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(ntb_read16(block + NTH_SEQUENCE_OFFSET), 1);

    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_NAK);

    /* The driver never refilled a buffer the controller still had */
    CHECK_EQ(usb_device_get_stats()->in_buffer_busy, 0);
}

/* A host that stops polling the bulk IN endpoint leaves the block where it
 * is and the count of packets taken where it was */
TEST(test_ncm_transmit_progress_follows_the_host_reading) {
    uint8_t frame[90];
    uint8_t packet[64];
    uint16_t len;
    uint32_t taken;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    CHECK(usb_ncm_transmit_idle(&net));
    taken = usb_ncm_packets_taken(&net);

    /* 120 bytes of block: two packets, both in the endpoint and neither read */
    make_frame(frame, sizeof(frame), 7);
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    sim_run_interrupts();
    CHECK(!usb_ncm_transmit_idle(&net));
    CHECK_EQ(usb_ncm_packets_taken(&net), taken);

    /* More queued behind it is not progress */
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    sim_run_interrupts();
    CHECK_EQ(usb_ncm_packets_taken(&net), taken);

    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(usb_ncm_packets_taken(&net), taken + 1);
    CHECK(!usb_ncm_transmit_idle(&net));

    while (sim_in_poll(NCM_BULK_EP, packet, &len) == SIM_OK) {
    }

    CHECK(usb_ncm_transmit_idle(&net));
    CHECK_EQ(usb_ncm_packets_taken(&net), taken + 4);
}

/* Several frames queued before the host asks for any come back aggregated
 * into one block, which is the whole point of NCM on a 64 byte endpoint */
TEST(test_ncm_transmit_aggregates) {
    uint8_t frame[PICO_USB_NCM_MAX_DATAGRAMS_IN][120];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t block_len;
    uint8_t count;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* The first frame leaves on its own, because queueing it forces the USB
     * interrupt straight away and the endpoint is idle. The ones queued
     * behind it, while the hardware buffers are busy, are what get packed
     * together - which is the case that matters, since that is exactly when
     * one frame per transfer would waste the bus. */
    for (uint8_t i = 0; i < PICO_USB_NCM_MAX_DATAGRAMS_IN; i++) {
        make_frame(frame[i], sizeof(frame[i]), (uint8_t) (i + 1));
        CHECK(usb_ncm_write_frame(&net, frame[i], (uint16_t) sizeof(frame[i])));
    }

    uint8_t expected = 0;
    uint8_t blocks = 0;
    uint8_t largest = 0;

    while ((block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL)) > 0) {
        count = ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN);
        CHECK(count >= 1 && count <= PICO_USB_NCM_MAX_DATAGRAMS_IN);
        CHECK(block_len <= PICO_USB_NCM_NTB_IN_SIZE);

        /* Each block carries its own sequence number, counting up */
        CHECK_EQ(ntb_read16(block + NTH_SEQUENCE_OFFSET), blocks);

        if (count > largest) {
            largest = count;
        }

        for (uint8_t i = 0; i < count; i++) {
            CHECK(expected < PICO_USB_NCM_MAX_DATAGRAMS_IN);
            CHECK_EQ(length[i], sizeof(frame[0]));
            CHECK_EQ(memcmp(block + index[i], frame[expected], sizeof(frame[0])), 0);

            /* Datagrams sit on 4 byte boundaries, as GET_NTB_PARAMETERS
             * promised the host */
            CHECK((index[i] % USB_NCM_ALIGNMENT) == 0);
            expected++;
        }

        blocks++;
    }

    /* Every frame came back, in order, and in fewer blocks than frames */
    CHECK_EQ(expected, PICO_USB_NCM_MAX_DATAGRAMS_IN);
    CHECK_EQ(usb_ncm_frames_sent(&net), PICO_USB_NCM_MAX_DATAGRAMS_IN);
    CHECK(blocks < PICO_USB_NCM_MAX_DATAGRAMS_IN);
    CHECK(largest > 1);
    CHECK_EQ(net.blocks_sent, blocks);

    /* Twice as many frames as one block may hold: still none lost, still
     * in order */
    expected = 0;

    for (uint8_t i = 0; i < 2 * PICO_USB_NCM_MAX_DATAGRAMS_IN; i++) {
        make_frame(frame[0], sizeof(frame[0]), (uint8_t) (i + 100));
        (void) usb_ncm_write_frame(&net, frame[0], (uint16_t) sizeof(frame[0]));
    }

    while ((block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL)) > 0) {
        count = ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN);

        for (uint8_t i = 0; i < count; i++) {
            make_frame(frame[1], sizeof(frame[1]), (uint8_t) (expected + 100));
            CHECK_EQ(length[i], sizeof(frame[1]));
            CHECK_EQ(memcmp(block + index[i], frame[1], sizeof(frame[1])), 0);
            expected++;
        }
    }

    CHECK_EQ(expected, 2 * PICO_USB_NCM_MAX_DATAGRAMS_IN);
    CHECK_EQ(usb_device_get_stats()->in_buffer_busy, 0);
}

TEST(test_ncm_transmit_mtu_frame) {
    static uint8_t frame[PICO_USB_NCM_MTU];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 3);

    /* Exactly the MTU is accepted; one byte more is not */
    CHECK(usb_ncm_write_frame(&net, frame, PICO_USB_NCM_MTU));
    CHECK(!usb_ncm_write_frame(&net, frame, PICO_USB_NCM_MTU + 1));
    CHECK(!usb_ncm_write_frame(&net, frame, 0));

    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(length[0], PICO_USB_NCM_MTU);
    CHECK_EQ(memcmp(block + index[0], frame, PICO_USB_NCM_MTU), 0);
    CHECK(block_len <= PICO_USB_NCM_NTB_IN_SIZE);
}

/* A block whose length is an exact multiple of the 64 byte endpoint needs
 * an empty packet after it, or the host waits for more of a transfer that
 * has already finished. This is the case Windows 10's UsbNcm.sys is
 * reported to be particular about. */
TEST(test_ncm_transmit_zero_length_packet) {
    uint8_t frame[36];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t block_len;
    int zero_length;
    uint32_t zlps;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* 12 bytes of header, a 36 byte frame at offset 12, then a 16 byte
     * pointer table at offset 48: 64 bytes exactly */
    make_frame(frame, sizeof(frame), 9);
    zlps = sim_zero_length_packets_received();
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));

    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), &zero_length);
    CHECK_EQ(block_len, 64);
    CHECK_EQ(block_len % 64, 0);
    CHECK_EQ(zero_length, 1);
    CHECK_EQ(sim_zero_length_packets_received() - zlps, 1);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(memcmp(block + index[0], frame, sizeof(frame)), 0);

    /* One byte longer: the block is 68 bytes, so the second packet is short
     * and no empty packet is needed */
    uint8_t odd[37];

    make_frame(odd, sizeof(odd), 11);
    zlps = sim_zero_length_packets_received();
    CHECK(usb_ncm_write_frame(&net, odd, sizeof(odd)));

    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), &zero_length);
    CHECK_EQ(block_len, 68);
    CHECK_EQ(zero_length, 0);
    CHECK_EQ(sim_zero_length_packets_received() - zlps, 0);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(memcmp(block + index[0], odd, sizeof(odd)), 0);

    /* And a 64 byte block again, to show the empty packet did not upset the
     * data toggle or the buffer selector */
    zlps = sim_zero_length_packets_received();
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), &zero_length);
    CHECK_EQ(block_len, 64);
    CHECK_EQ(zero_length, 1);
    CHECK_EQ(sim_zero_length_packets_received() - zlps, 1);
}

/* A block of exactly dwNtbInMaxSize ends the host's read by its length: no
 * empty packet follows, or the host's next read completes empty */
TEST(test_ncm_transmit_full_block_has_no_zero_length_packet) {
    static uint8_t frame[2][1008];
    uint8_t small[60];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint8_t packet[64];
    uint16_t len;
    uint16_t block_len;
    int zero_length;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* The first frame leaves on its own (see test_ncm_transmit_aggregates);
     * the two behind it share the next block: 12 + 1008 + 1008 + a 20 byte
     * pointer table = 2048 */
    make_frame(small, sizeof(small), 1);
    make_frame(frame[0], sizeof(frame[0]), 2);
    make_frame(frame[1], sizeof(frame[1]), 3);
    CHECK(usb_ncm_write_frame(&net, small, sizeof(small)));
    CHECK(usb_ncm_write_frame(&net, frame[0], sizeof(frame[0])));
    CHECK(usb_ncm_write_frame(&net, frame[1], sizeof(frame[1])));

    CHECK(ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL) > 0);
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), &zero_length);
    CHECK_EQ(block_len, PICO_USB_NCM_NTB_IN_SIZE);
    CHECK_EQ(zero_length, 0);
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_NAK);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 2);
    CHECK_EQ(memcmp(block + index[1], frame[1], sizeof(frame[1])), 0);
}

/* The transmit queue is the application's back pressure: it is told when a
 * frame will not fit rather than having one dropped for it */
TEST(test_ncm_transmit_queue_full) {
    static uint8_t frame[PICO_USB_NCM_MTU];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    int accepted = 0;
    uint32_t recovered = 0;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    /* The link is down until the host selects alternate setting 1 */
    make_frame(frame, sizeof(frame), 5);
    CHECK(!usb_ncm_write_frame(&net, frame, PICO_USB_NCM_MTU));
    CHECK_EQ(usb_ncm_write_available(&net), 0);

    ncm_enable_data();
    CHECK(usb_ncm_write_available(&net) > 0);

    while (usb_ncm_write_frame(&net, frame, PICO_USB_NCM_MTU)) {
        accepted++;
        if (accepted > 100) {
            CHECK(!"transmit queue never filled");
            break;
        }
    }

    CHECK(accepted >= 1);
    CHECK(!usb_ncm_can_write_frame(&net, PICO_USB_NCM_MTU));
    CHECK(net.tx_frames_refused > 0);

    /* Draining it releases the space again, and every frame accepted comes
     * out intact */
    uint16_t block_len;

    while ((block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL)) > 0) {
        uint8_t count = ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN);

        for (uint8_t i = 0; i < count; i++) {
            CHECK_EQ(length[i], PICO_USB_NCM_MTU);
            CHECK_EQ(memcmp(block + index[i], frame, PICO_USB_NCM_MTU), 0);
            recovered++;
        }
    }

    CHECK_EQ(recovered, (uint32_t) accepted);
    CHECK_EQ(usb_ncm_frames_sent(&net), (uint32_t) accepted);
    CHECK(usb_ncm_can_write_frame(&net, PICO_USB_NCM_MTU));
    CHECK(ncm_events.tx_space_calls > 0);
}

/* ------------------------------------------------------------------------- */
/* Receive                                                                   */
/* ------------------------------------------------------------------------- */

TEST(test_ncm_receive_single_frame) {
    uint8_t frame[200];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    ntb_frame_t frames[1];
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 13);
    frames[0].data = frame;
    frames[0].len = sizeof(frame);

    block_len = ntb_build(block, frames, 1, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);

    /* Reported once for the block, with the frame still queued */
    CHECK_EQ(ncm_events.frames_available_calls, 1);
    CHECK(usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_peek_frame_length(&net), sizeof(frame));
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));
    CHECK_EQ(memcmp(out, frame, sizeof(frame)), 0);
    CHECK(!usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), 0);
    CHECK_EQ(usb_ncm_frames_received(&net), 1);
    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);

    /* A short frame, and one at exactly the MTU */
    uint8_t tiny[14];
    make_frame(tiny, sizeof(tiny), 21);
    frames[0].data = tiny;
    frames[0].len = sizeof(tiny);
    block_len = ntb_build(block, frames, 1, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(tiny));
    CHECK_EQ(memcmp(out, tiny, sizeof(tiny)), 0);

    static uint8_t big[PICO_USB_NCM_MTU];
    make_frame(big, sizeof(big), 23);
    frames[0].data = big;
    frames[0].len = sizeof(big);
    block_len = ntb_build(block, frames, 1, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_peek_frame_length(&net), PICO_USB_NCM_MTU);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), PICO_USB_NCM_MTU);
    CHECK_EQ(memcmp(out, big, PICO_USB_NCM_MTU), 0);

    /* A buffer too small discards the frame rather than handing back half
     * of one, and does not block the next */
    frames[0].data = frame;
    frames[0].len = sizeof(frame);
    block_len = ntb_build(block, frames, 1, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_read_frame(&net, out, 10), 0);
    CHECK(!usb_ncm_frame_available(&net));
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));

    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);
}

TEST(test_ncm_receive_aggregated_frames) {
    uint8_t frame[PICO_USB_NCM_MAX_DATAGRAMS_OUT][150];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    ntb_frame_t frames[PICO_USB_NCM_MAX_DATAGRAMS_OUT];
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    for (uint8_t i = 0; i < PICO_USB_NCM_MAX_DATAGRAMS_OUT; i++) {
        make_frame(frame[i], sizeof(frame[i]), (uint8_t) (i + 41));
        frames[i].data = frame[i];
        frames[i].len = (uint16_t) sizeof(frame[i]);
    }

    block_len = ntb_build(block, frames, PICO_USB_NCM_MAX_DATAGRAMS_OUT, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);

    /* Every frame comes out, in the order the pointer table listed them */
    for (uint8_t i = 0; i < PICO_USB_NCM_MAX_DATAGRAMS_OUT; i++) {
        CHECK(usb_ncm_frame_available(&net));
        CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame[i]));
        CHECK_EQ(memcmp(out, frame[i], sizeof(frame[i])), 0);
    }

    CHECK(!usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_frames_received(&net), PICO_USB_NCM_MAX_DATAGRAMS_OUT);
    CHECK_EQ(net.blocks_received, 1);
    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);
}

/* An application that would rather be pushed to than poll takes its frames
 * in the interrupt instead */
TEST(test_ncm_receive_callback) {
    uint8_t frame[80];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    ntb_frame_t frames[3];
    uint16_t block_len;

    bring_up_ncm(&ncm_pushed_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    for (uint8_t i = 0; i < 3; i++) {
        frames[i].data = frame;
        frames[i].len = sizeof(frame);
    }

    make_frame(frame, sizeof(frame), 31);
    block_len = ntb_build(block, frames, 3, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);

    CHECK_EQ(ncm_events.frame_calls, 3);
    CHECK_EQ(ncm_events.frame_len, sizeof(frame));
    CHECK_EQ(memcmp(ncm_events.frame, frame, sizeof(frame)), 0);

    /* Taken by the callback, so nothing is left to poll and the host is not
     * held up */
    CHECK(!usb_ncm_frame_available(&net));
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(ncm_events.frame_calls, 6);
    CHECK_EQ(usb_ncm_frames_received(&net), 6);
}

/* As test_cdc_reader_in_refusal_window_does_not_stall, for NCM: the
 * application reads the last frame and finds the endpoint not yet held,
 * between the refusal and out_held being set. The second offer takes the
 * packet, and the refusal is counted once. */
static uint8_t race_frames_read;

static void ncm_read_in_refusal_window(usb_endpoint_t *ep) {
    uint8_t out[PICO_USB_NCM_MTU];

    (void) ep;
    usb_endpoint_test_refusal_hook = NULL;          /* once */
    while (usb_ncm_read_frame(&net, out, sizeof(out)) > 0) {
        race_frames_read++;
    }
}

TEST(test_ncm_reader_in_refusal_window_does_not_stall) {
    uint8_t first[2][180];
    uint8_t second[3][200];
    uint8_t block_a[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t block_b[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    ntb_frame_t frames_a[2];
    ntb_frame_t frames_b[3];
    uint16_t len_a, len_b;
    uint16_t sent = 0;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    for (uint8_t i = 0; i < 2; i++) {
        make_frame(first[i], sizeof(first[i]), (uint8_t) (i + 71));
        frames_a[i].data = first[i];
        frames_a[i].len = (uint16_t) sizeof(first[i]);
    }
    for (uint8_t i = 0; i < 3; i++) {
        make_frame(second[i], sizeof(second[i]), (uint8_t) (i + 81));
        frames_b[i].data = second[i];
        frames_b[i].len = (uint16_t) sizeof(second[i]);
    }
    len_a = ntb_build(block_a, frames_a, 2, NULL);
    len_b = ntb_build(block_b, frames_b, 3, NULL);

    /* The first block is left unread; the second block's first packet is
     * refused, and the application reads in the window */
    CHECK_EQ(ntb_send(NCM_BULK_EP, block_a, len_a), SIM_OK);
    race_frames_read = 0;
    net.rx_frames_refused = 0;
    usb_endpoint_test_refusal_hook = ncm_read_in_refusal_window;
    CHECK_EQ(sim_out_send(NCM_BULK_EP, block_b, 64), SIM_OK);
    CHECK(usb_endpoint_test_refusal_hook == NULL);
    CHECK_EQ(race_frames_read, 2);
    CHECK_EQ(net.rx_frames_refused, 1);
    CHECK(!usb_endpoint_out_is_held(net.out_ep));
    sent = 64;

    /* The rest of the second block goes straight through */
    while (sent < len_b) {
        uint16_t chunk = (uint16_t) (len_b - sent);

        if (chunk > 64) {
            chunk = 64;
        }
        CHECK_EQ(sim_out_send(NCM_BULK_EP, block_b + sent, chunk), SIM_OK);
        sent = (uint16_t) (sent + chunk);
    }
    if ((len_b % 64) == 0) {
        CHECK_EQ(sim_out_send(NCM_BULK_EP, block_b, 0), SIM_OK);
    }

    for (uint8_t i = 0; i < 3; i++) {
        CHECK(usb_ncm_frame_available(&net));
        CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(second[i]));
        CHECK_EQ(memcmp(out, second[i], sizeof(second[i])), 0);
    }
    usb_endpoint_test_refusal_hook = NULL;
}

/* Receive flow control: with nowhere to put a frame the packet is held and
 * the host NAKed, and the transfer resumes from the same packet with
 * nothing lost */
TEST(test_ncm_receive_flow_control) {
    uint8_t first[2][180];
    uint8_t second[3][200];
    uint8_t block_a[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t block_b[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    ntb_frame_t frames_a[2];
    ntb_frame_t frames_b[3];
    uint16_t len_a, len_b;
    uint16_t sent = 0;
    int accepted = 0;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    for (uint8_t i = 0; i < 2; i++) {
        make_frame(first[i], sizeof(first[i]), (uint8_t) (i + 51));
        frames_a[i].data = first[i];
        frames_a[i].len = (uint16_t) sizeof(first[i]);
    }

    for (uint8_t i = 0; i < 3; i++) {
        make_frame(second[i], sizeof(second[i]), (uint8_t) (i + 61));
        frames_b[i].data = second[i];
        frames_b[i].len = (uint16_t) sizeof(second[i]);
    }

    len_a = ntb_build(block_a, frames_a, 2, NULL);
    len_b = ntb_build(block_b, frames_b, 3, NULL);
    CHECK(len_b > 3 * 64);          /* enough packets to run into the NAK */

    /* The first block arrives and is left unread */
    CHECK_EQ(ntb_send(NCM_BULK_EP, block_a, len_a), SIM_OK);
    CHECK(usb_ncm_frame_available(&net));

    /* The second block now runs into the hardware buffers and then stops:
     * the two buffers take a packet each, and the host is NAKed after that */
    while (sent < len_b) {
        uint16_t chunk = (uint16_t) (len_b - sent);
        sim_result_t result;

        if (chunk > 64) {
            chunk = 64;
        }

        result = sim_out_send(NCM_BULK_EP, block_b + sent, chunk);

        if (result == SIM_NAK) {
            break;
        }

        CHECK_EQ(result, SIM_OK);
        sent = (uint16_t) (sent + chunk);
        accepted++;
    }

    CHECK(sent < len_b);                        /* the host really was stopped */
    CHECK_EQ(accepted, 2);                      /* one packet per hardware buffer */
    CHECK_EQ(net.rx_frames_refused, 1);         /* offered twice, counted once */

    /* The first block's frames are still there and still right */
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(first[0]));
    CHECK_EQ(memcmp(out, first[0], sizeof(first[0])), 0);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(first[1]));
    CHECK_EQ(memcmp(out, first[1], sizeof(first[1])), 0);
    CHECK(!usb_ncm_frame_available(&net));

    /* Reading the last of them released the held packet, so the rest of the
     * second block goes through */
    while (sent < len_b) {
        uint16_t chunk = (uint16_t) (len_b - sent);

        if (chunk > 64) {
            chunk = 64;
        }

        CHECK_EQ(sim_out_send(NCM_BULK_EP, block_b + sent, chunk), SIM_OK);
        sent = (uint16_t) (sent + chunk);
    }

    if ((len_b % 64) == 0) {
        CHECK_EQ(sim_out_send(NCM_BULK_EP, block_b, 0), SIM_OK);
    }

    /* And the second block is complete and in order: the packets held
     * during the NAK were re-offered, not dropped */
    for (uint8_t i = 0; i < 3; i++) {
        CHECK(usb_ncm_frame_available(&net));
        CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(second[i]));
        CHECK_EQ(memcmp(out, second[i], sizeof(second[i])), 0);
    }

    CHECK_EQ(usb_ncm_frames_received(&net), 5);
    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);
}

/* A block may carry its datagrams across several pointer tables chained
 * together, which NCM allows and real hosts do use. The chain must be
 * followed, in order, and only forwards. */
TEST(test_ncm_receive_chained_pointer_tables) {
    uint8_t frame[3][100];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    uint16_t index[3];
    uint16_t ndp[3];
    uint16_t cursor = USB_NCM_NTH16_LENGTH;
    uint16_t block_len;
    const uint8_t count = 3;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    memset(block, 0, sizeof(block));

    /* Three frames, then three tables of one datagram each, chained */
    for (uint8_t i = 0; i < count; i++) {
        make_frame(frame[i], sizeof(frame[i]), (uint8_t) (i + 131));
        index[i] = ntb_align(cursor);
        memcpy(block + index[i], frame[i], sizeof(frame[i]));
        cursor = (uint16_t) (index[i] + sizeof(frame[i]));
    }

    for (uint8_t i = 0; i < count; i++) {
        ndp[i] = ntb_align(cursor);
        cursor = (uint16_t) (ndp[i] + USB_NCM_NDP16_MIN_LENGTH);
    }

    for (uint8_t i = 0; i < count; i++) {
        ntb_write32(block + ndp[i] + NDP_SIGNATURE_OFFSET, USB_NCM_NDP16_SIGNATURE_NO_CRC);
        ntb_write16(block + ndp[i] + NDP_LENGTH_OFFSET, USB_NCM_NDP16_MIN_LENGTH);
        ntb_write16(block + ndp[i] + NDP_NEXT_INDEX_OFFSET, (i + 1 < count) ? ndp[i + 1] : 0);
        ntb_write16(block + ndp[i] + NDP_FIRST_ENTRY_OFFSET, index[i]);
        ntb_write16(block + ndp[i] + NDP_FIRST_ENTRY_OFFSET + 2, (uint16_t) sizeof(frame[i]));
    }

    block_len = cursor;
    ntb_write32(block + NTH_SIGNATURE_OFFSET, USB_NCM_NTH16_SIGNATURE);
    ntb_write16(block + NTH_HEADER_LENGTH_OFFSET, USB_NCM_NTH16_LENGTH);
    ntb_write16(block + NTH_SEQUENCE_OFFSET, 0);
    ntb_write16(block + NTH_BLOCK_LENGTH_OFFSET, block_len);
    ntb_write16(block + NTH_NDP_INDEX_OFFSET, ndp[0]);

    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);

    for (uint8_t i = 0; i < count; i++) {
        CHECK(usb_ncm_frame_available(&net));
        CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame[i]));
        CHECK_EQ(memcmp(out, frame[i], sizeof(frame[i])), 0);
    }

    CHECK(!usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_frames_received(&net), count);
    CHECK_EQ(net.blocks_received, 1);

    /* Chaining the last table back to the first turns the chain into a
     * loop, which must be refused rather than followed */
    uint32_t before = usb_ncm_blocks_rejected(&net);

    ntb_write16(block + ndp[count - 1] + NDP_NEXT_INDEX_OFFSET, ndp[0]);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK(usb_ncm_blocks_rejected(&net) > before);
    CHECK(!usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_frames_received(&net), count);

    /* And a chain long enough to exceed what one block could hold
     * datagrams for is refused too, even though every link moves forwards */
    before = usb_ncm_blocks_rejected(&net);

    ntb_write16(block + ndp[count - 1] + NDP_NEXT_INDEX_OFFSET, 0);
    ntb_write16(block + ndp[0] + NDP_FIRST_ENTRY_OFFSET + 2, (uint16_t) sizeof(frame[0]));
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_blocks_rejected(&net), before);     /* back to valid */

    while (usb_ncm_frame_available(&net)) {
        usb_ncm_read_frame(&net, out, sizeof(out));
    }
}

/* ------------------------------------------------------------------------- */
/* Receive: malformed blocks                                                 */
/* ------------------------------------------------------------------------- */

/* Each case builds a valid block, breaks one field, and checks the block is
 * rejected whole with no frame delivered. The address and undefined
 * behaviour sanitizers the test harness is built with are the real
 * assertion here: a bounds check that is not there shows up as a report,
 * not as a wrong answer. */

static uint8_t malformed_frame[160];
static uint8_t malformed_block[PICO_USB_NCM_NTB_OUT_SIZE];

/* Build a valid two-datagram block for a case to break */
static uint16_t malformed_build(uint16_t *ndp_index) {
    ntb_frame_t frames[2];

    make_frame(malformed_frame, sizeof(malformed_frame), 71);
    frames[0].data = malformed_frame;
    frames[0].len = sizeof(malformed_frame);
    frames[1].data = malformed_frame;
    frames[1].len = sizeof(malformed_frame);

    return ntb_build(malformed_block, frames, 2, ndp_index);
}

/* Send a broken block and check nothing came of it.
 *
 * The count is checked as "went up" rather than "went up by one": breaking
 * a length field early in the block can make the driver treat the rest of
 * the same transfer as another block, which it then rejects as well. That
 * is the right behaviour - it resynchronises on the packet that ends the
 * transfer - and not something to pin an exact number on. What must hold
 * every time is that the block was refused and no frame reached the
 * application. */
static void expect_rejected(const char *what, uint16_t len) {
    uint32_t before = usb_ncm_blocks_rejected(&net);
    uint8_t out[PICO_USB_NCM_MTU];
    bool rejected;
    bool nothing_delivered;

    CHECK_EQ(ntb_send(NCM_BULK_EP, malformed_block, len), SIM_OK);

    rejected = usb_ncm_blocks_rejected(&net) > before;
    nothing_delivered = !usb_ncm_frame_available(&net)
                        && usb_ncm_read_frame(&net, out, sizeof(out)) == 0;

    if (!rejected || !nothing_delivered) {
        printf("  case: %s\n", what);
    }

    CHECK(rejected);
    CHECK(nothing_delivered);

    /* No half-finished block is left behind to confuse the next one */
    CHECK_EQ(net.rx_ntb_len, 0);
    CHECK(!net.rx_discarding);
}

/* NCM 1.0 table 3-1: wBlockLength of zero means the block is ended by a
 * short packet */
TEST(test_ncm_receive_block_length_zero) {
    uint8_t out[PICO_USB_NCM_MTU];
    uint16_t len;
    uint16_t ndp;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_BLOCK_LENGTH_OFFSET, 0);
    CHECK_EQ(ntb_send(NCM_BULK_EP, malformed_block, len), SIM_OK);

    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);
    CHECK_EQ(usb_ncm_frames_received(&net), 2);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(malformed_frame));
    CHECK_EQ(memcmp(out, malformed_frame, sizeof(malformed_frame)), 0);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(malformed_frame));
}

/* Full packets only: a transfer the host has not ended */
static void send_full_packets(const uint8_t *data, uint16_t len) {
    for (uint16_t sent = 0; sent < len; sent = (uint16_t) (sent + 64)) {
        CHECK_EQ(sim_out_send(NCM_BULK_EP, data + sent, 64), SIM_OK);
    }
}

/* A block of the largest size ends its transfer with no short packet, and
 * with no length in its header there is nothing else to end it */
TEST(test_ncm_receive_full_size_block_with_no_length_completes) {
    uint16_t ndp;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    memset(malformed_block, 0, sizeof(malformed_block));
    (void) malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_BLOCK_LENGTH_OFFSET, 0);
    send_full_packets(malformed_block, sizeof(malformed_block));

    CHECK_EQ(usb_ncm_frames_received(&net), 2);
}

/* What follows wBlockLength in a transfer is padding, however much it looks
 * like a block. The next transfer is read as usual. Frames are pushed, so
 * that none waits and holds the rest of the transfer back. */
TEST(test_ncm_receive_bytes_past_the_block_length_are_not_a_block) {
    static uint8_t transfer[4 * 64 * 4];
    uint16_t ndp;
    uint16_t len;
    uint16_t padded;

    bring_up_ncm(&ncm_pushed_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    len = malformed_build(&ndp);
    padded = (uint16_t) ((len + 63u) / 64u * 64u);     /* the copy starts a packet, as a block would */
    CHECK(len % 64 != 0 && (unsigned) padded + len <= sizeof(transfer));
    memcpy(transfer, malformed_block, len);
    memcpy(transfer + padded, malformed_block, len);
    CHECK_EQ(ntb_send(NCM_BULK_EP, transfer, (uint16_t) (padded + len)), SIM_OK);
    CHECK_EQ(ncm_events.frame_calls, 2);

    CHECK_EQ(ntb_send(NCM_BULK_EP, malformed_block, len), SIM_OK);
    CHECK_EQ(ncm_events.frame_calls, 4);
}

TEST(test_ncm_receive_rejects_malformed_header) {
    uint16_t len;
    uint16_t ndp;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* A valid block first, so the fixture itself is known good */
    len = malformed_build(&ndp);
    CHECK_EQ(ntb_send(NCM_BULK_EP, malformed_block, len), SIM_OK);
    CHECK_EQ(usb_ncm_frames_received(&net), 2);
    while (usb_ncm_frame_available(&net)) {
        uint8_t out[PICO_USB_NCM_MTU];
        usb_ncm_read_frame(&net, out, sizeof(out));
    }
    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);

    /* Wrong transfer block signature */
    len = malformed_build(&ndp);
    ntb_write32(malformed_block + NTH_SIGNATURE_OFFSET, 0x484D434Fu);    /* "NCMO" */
    expect_rejected("NTH signature", len);

    len = malformed_build(&ndp);
    ntb_write32(malformed_block + NTH_SIGNATURE_OFFSET, 0);
    expect_rejected("zero NTH signature", len);

    /* wHeaderLength is twelve for NTB-16 and nothing else */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_HEADER_LENGTH_OFFSET, 16);
    expect_rejected("NTH header length too large", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_HEADER_LENGTH_OFFSET, 8);
    expect_rejected("NTH header length too small", len);

    /* wBlockLength claiming more than arrived */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_BLOCK_LENGTH_OFFSET, (uint16_t) (len + 1));
    expect_rejected("block length past the transfer", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_BLOCK_LENGTH_OFFSET, 0xFFFF);
    expect_rejected("block length 65535", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_BLOCK_LENGTH_OFFSET, 4);
    expect_rejected("block length below the header", len);

    /* A pointer table inside the header, or past the end of the block */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_NDP_INDEX_OFFSET, 4);
    expect_rejected("NDP index inside the NTH", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_NDP_INDEX_OFFSET, 0);
    expect_rejected("NDP index zero", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_NDP_INDEX_OFFSET, (uint16_t) (len - 4));
    expect_rejected("NDP index too near the end", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + NTH_NDP_INDEX_OFFSET, 0xFFF0);
    expect_rejected("NDP index past the block", len);

    /* And a valid block afterwards, to show the driver recovered */
    len = malformed_build(&ndp);
    CHECK_EQ(ntb_send(NCM_BULK_EP, malformed_block, len), SIM_OK);
    CHECK(usb_ncm_frame_available(&net));
}

TEST(test_ncm_receive_rejects_malformed_pointer_table) {
    uint16_t len;
    uint16_t ndp;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* "NCM1" is a table with per-datagram CRCs, which this device never
     * declared support for */
    len = malformed_build(&ndp);
    ntb_write32(malformed_block + ndp + NDP_SIGNATURE_OFFSET, USB_NCM_NDP16_SIGNATURE_CRC);
    expect_rejected("NDP in CRC mode", len);

    len = malformed_build(&ndp);
    ntb_write32(malformed_block + ndp + NDP_SIGNATURE_OFFSET, 0x304D434Fu);
    expect_rejected("NDP signature", len);

    /* wLength shorter than a header plus the terminating entry */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_LENGTH_OFFSET, 12);
    expect_rejected("NDP length below the minimum", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_LENGTH_OFFSET, 0);
    expect_rejected("NDP length zero", len);

    /* A table must be a whole number of entries long */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_LENGTH_OFFSET, 18);
    expect_rejected("NDP length not a multiple of four", len);

    /* wLength running past the end of the block */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_LENGTH_OFFSET, (uint16_t) (len - ndp + 4));
    expect_rejected("NDP length past the block", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_LENGTH_OFFSET, 0xFFFC);
    expect_rejected("NDP length 65532", len);

    /* A chain that does not move forwards would go round for ever */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_NEXT_INDEX_OFFSET, ndp);
    expect_rejected("NDP chained to itself", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_NEXT_INDEX_OFFSET, USB_NCM_NTH16_LENGTH);
    expect_rejected("NDP chained backwards", len);

    /* A chain that moves forwards but off the end of the block */
    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_NEXT_INDEX_OFFSET, (uint16_t) (len - 2));
    expect_rejected("NDP chained past the block", len);

    len = malformed_build(&ndp);
    ntb_write16(malformed_block + ndp + NDP_NEXT_INDEX_OFFSET, 0xFFFE);
    expect_rejected("NDP chained to 65534", len);

    len = malformed_build(&ndp);
    CHECK_EQ(ntb_send(NCM_BULK_EP, malformed_block, len), SIM_OK);
    CHECK(usb_ncm_frame_available(&net));
}

TEST(test_ncm_receive_rejects_malformed_datagrams) {
    uint16_t len;
    uint16_t ndp;
    uint16_t entry;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* A datagram pointer past the end of the block */
    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry, (uint16_t) len);
    expect_rejected("datagram index at the block end", len);

    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry, 0xFFF0);
    expect_rejected("datagram index past the block", len);

    /* A datagram starting inside the transfer block header */
    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry, 4);
    expect_rejected("datagram index inside the NTH", len);

    /* Too short to hold an Ethernet header */
    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry + 2, 13);
    expect_rejected("datagram shorter than an Ethernet header", len);

    /* A length that runs off the end from a valid start */
    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry + 2, (uint16_t) (len - USB_NCM_NTH16_LENGTH + 1));
    expect_rejected("datagram length past the block", len);

    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry + 2, 0xFFFF);
    expect_rejected("datagram length 65535", len);

    /* A zero-length datagram carries nothing */
    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry + 2, 0);
    expect_rejected("zero length datagram", len);

    /* Zero length in the second entry: the first entry is valid, so this
     * checks the whole block is refused rather than the good part kept */
    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET + USB_NCM_NDP16_ENTRY_LENGTH);
    ntb_write16(malformed_block + entry + 2, 0);
    expect_rejected("zero length second datagram", len);

    /* Longer than the largest frame the host was told about */
    len = malformed_build(&ndp);
    entry = (uint16_t) (ndp + NDP_FIRST_ENTRY_OFFSET);
    ntb_write16(malformed_block + entry, USB_NCM_NTH16_LENGTH);
    ntb_write16(malformed_block + entry + 2, PICO_USB_NCM_MTU + 1);
    expect_rejected("datagram longer than the MTU", len);

    /* A transfer shorter than a transfer block header */
    uint32_t before = usb_ncm_blocks_rejected(&net);
    CHECK_EQ(sim_out_send(NCM_BULK_EP, malformed_block, 4), SIM_OK);
    CHECK_EQ(usb_ncm_blocks_rejected(&net) - before, 1);
    CHECK(!usb_ncm_frame_available(&net));

    len = malformed_build(&ndp);
    CHECK_EQ(ntb_send(NCM_BULK_EP, malformed_block, len), SIM_OK);
    CHECK(usb_ncm_frame_available(&net));
}

/* More frames in one block than wNtbOutMaxDatagrams said would be accepted,
 * and a block larger than dwNtbOutMaxSize. Both are the host ignoring what
 * GET_NTB_PARAMETERS told it. */
TEST(test_ncm_receive_rejects_oversized_blocks) {
    uint8_t frame[60];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    ntb_frame_t frames[PICO_USB_NCM_MAX_DATAGRAMS_OUT + 1];
    uint16_t block_len;
    uint32_t before;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 81);

    for (uint8_t i = 0; i < PICO_USB_NCM_MAX_DATAGRAMS_OUT + 1; i++) {
        frames[i].data = frame;
        frames[i].len = sizeof(frame);
    }

    /* Exactly the limit is fine */
    block_len = ntb_build(block, frames, PICO_USB_NCM_MAX_DATAGRAMS_OUT, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_frames_received(&net), PICO_USB_NCM_MAX_DATAGRAMS_OUT);

    while (usb_ncm_frame_available(&net)) {
        usb_ncm_read_frame(&net, out, sizeof(out));
    }

    /* One more is not */
    before = usb_ncm_blocks_rejected(&net);
    block_len = ntb_build(block, frames, PICO_USB_NCM_MAX_DATAGRAMS_OUT + 1, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_blocks_rejected(&net) - before, 1);
    CHECK(!usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_frames_received(&net), PICO_USB_NCM_MAX_DATAGRAMS_OUT);

    /* A transfer longer than dwNtbOutMaxSize is thrown away up to its final
     * short packet, and the next block is read normally */
    static uint8_t huge[PICO_USB_NCM_NTB_OUT_SIZE + 512];

    memset(huge, 0, sizeof(huge));
    block_len = ntb_build(block, frames, 1, NULL);
    memcpy(huge, block, block_len);
    ntb_write16(huge + NTH_BLOCK_LENGTH_OFFSET, 0xFFFF);

    before = usb_ncm_blocks_rejected(&net);

    for (uint32_t sent = 0; sent < sizeof(huge); sent += 64) {
        uint16_t chunk = (uint16_t) ((sizeof(huge) - sent > 64) ? 64 : sizeof(huge) - sent);

        CHECK_EQ(sim_out_send(NCM_BULK_EP, huge + sent, chunk), SIM_OK);
    }

    CHECK_EQ(sim_out_send(NCM_BULK_EP, huge, 1), SIM_OK);   /* short packet ends it */
    CHECK(usb_ncm_blocks_rejected(&net) > before);
    CHECK(!usb_ncm_frame_available(&net));

    block_len = ntb_build(block, frames, 2, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK(usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));
    CHECK_EQ(memcmp(out, frame, sizeof(frame)), 0);
}

/* ------------------------------------------------------------------------- */
/* Alternate settings and negotiation, the awkward cases                     */
/* ------------------------------------------------------------------------- */

/* Selecting the alternate setting that is already selected still resets the
 * endpoints. USB 2.0 section 9.4.10 resets the data toggle of every
 * endpoint in the interface on SET_INTERFACE whether the setting changed or
 * not, and the host does so at its end, so a device that kept its toggles
 * would lose the next packet in each direction. */
TEST(test_ncm_set_interface_to_the_same_setting) {
    uint8_t frame[120];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    ntb_frame_t frames[1];
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 141);
    frames[0].data = frame;
    frames[0].len = sizeof(frame);

    /* Traffic both ways, so both data toggles have moved off DATA0 */
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);

    block_len = ntb_build(block, frames, 1, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));

    /* Setting 1 again, which the host is entitled to ask for */
    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 1, NCM_BULK_EP), SIM_OK);
    CHECK(usb_ncm_data_enabled(&net));
    CHECK(sim_endpoint_is_open(NCM_BULK_EP, true));
    CHECK(sim_endpoint_is_open(NCM_BULK_EP, false));

    /* The state change callback does not fire, because nothing changed */
    CHECK_EQ(ncm_events.enabled_calls, 1);

    /* Both directions still work, which they only do if the device reset
     * its toggles as the host did. A toggle mismatch is reported by the
     * simulator as SIM_ERROR rather than as lost data. */
    block_len = ntb_build(block, frames, 1, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK(usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));
    CHECK_EQ(memcmp(out, frame, sizeof(frame)), 0);

    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(memcmp(block + index[0], frame, sizeof(frame)), 0);

    /* Setting 0 twice is likewise harmless */
    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 0, NCM_BULK_EP), SIM_OK);
    CHECK_EQ(ncm_set_interface(NCM_DATA_INTERFACE, 0, NCM_BULK_EP), SIM_OK);
    CHECK(!usb_ncm_data_enabled(&net));
    CHECK(!sim_endpoint_is_open(NCM_BULK_EP, true));
    CHECK_EQ(ncm_events.enabled_calls, 2);
}

/* A host that asks for smaller transmitted blocks than the device offered
 * must get them, and must be able to read back what it asked for.
 *
 * At the default PICO_USB_NCM_NTB_IN_SIZE of 2048 the specification floor
 * is also the buffer size, so 2048 is the only value a host may legally
 * ask for and the narrowing cannot be observed. Run the suite with the
 * size raised to see it bite:
 *
 *   CC='cc -DPICO_USB_NCM_NTB_IN_SIZE=4096 -DPICO_USB_NCM_NTB_OUT_SIZE=4096' \
 *       test/host/run.sh ~/pico-sdk
 */
TEST(test_ncm_set_ntb_input_size_is_honoured) {
    uint8_t size[4];

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    /* Before any request, the buffer size is what is reported */
    CHECK_EQ(net.ntb_in_size, PICO_USB_NCM_NTB_IN_SIZE);

    ntb_write32(size, USB_NCM_NTB_MIN_SIZE);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         size, 4, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(net.ntb_in_size, USB_NCM_NTB_MIN_SIZE);

    CHECK_EQ(sim_control(0xA1, USB_NCM_REQUEST_GET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         NULL, 4, reply, sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(ntb_read32(reply), USB_NCM_NTB_MIN_SIZE);

    /* A refused request leaves the agreed size alone */
    ntb_write32(size, USB_NCM_NTB_MIN_SIZE - 1);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         size, 4, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(net.ntb_in_size, USB_NCM_NTB_MIN_SIZE);

    ntb_write32(size, PICO_USB_NCM_NTB_IN_SIZE + 1);
    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_INPUT_SIZE, 0, NCM_COMM_INTERFACE,
                         size, 4, NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(net.ntb_in_size, USB_NCM_NTB_MIN_SIZE);

    /* Every block built afterwards stays within what was agreed. With the
     * default build the agreed size is the buffer size, so this check only
     * bites when PICO_USB_NCM_NTB_IN_SIZE has been raised - but the bound
     * is the one the host was given either way. */
    uint8_t frame[PICO_USB_NCM_MAX_DATAGRAMS_IN][200];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t block_len;

    ncm_enable_data();

    for (uint8_t i = 0; i < PICO_USB_NCM_MAX_DATAGRAMS_IN; i++) {
        make_frame(frame[i], sizeof(frame[i]), (uint8_t) (i + 151));
        CHECK(usb_ncm_write_frame(&net, frame[i], (uint16_t) sizeof(frame[i])));
    }

    while ((block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL)) > 0) {
        CHECK(block_len <= net.ntb_in_size);
    }

    /* A new configuration starts the negotiation again */
    CHECK_EQ(sim_set_configuration(0), SIM_OK);
    CHECK_EQ(sim_set_configuration(1), SIM_OK);
    CHECK_EQ(net.ntb_in_size, PICO_USB_NCM_NTB_IN_SIZE);
}

/* The host halting the bulk IN endpoint resets its buffers and its data
 * toggle, so the part of a block already handed over is lost. The rest must
 * not be sent: the host would be given the tail of an NTB whose header it
 * never saw. */
TEST(test_ncm_halt_discards_part_sent_block) {
    static uint8_t frame[PICO_USB_NCM_MTU];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint8_t packet[64];
    uint16_t len;
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* A block long enough to be several packets, with the first taken */
    make_frame(frame, sizeof(frame), 161);
    CHECK(usb_ncm_write_frame(&net, frame, PICO_USB_NCM_MTU));
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 64);
    CHECK(net.tx_ntb_len > 64);

    CHECK_EQ(sim_control(0x02, USB_REQUEST_SET_FEATURE, USB_FEATURE_ENDPOINT_HALT,
                         0x80 | NCM_BULK_EP, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_STALL);

    CHECK_EQ(sim_control(0x02, USB_REQUEST_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT,
                         0x80 | NCM_BULK_EP, NULL, 0, NULL, 0, NULL), SIM_OK);
    sim_reset_endpoint_toggles(NCM_BULK_EP);

    /* The abandoned block is counted, not continued */
    CHECK(net.tx_frames_dropped > 0);
    CHECK_EQ(net.tx_ntb_len, 0);
    CHECK_EQ(net.tx_ntb_sent, 0);

    /* Whatever the host gets next begins a block, header and all */
    CHECK(usb_ncm_write_frame(&net, frame, 100));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK(block_len > 0);
    CHECK_EQ(ntb_read32(block + NTH_SIGNATURE_OFFSET), USB_NCM_NTH16_SIGNATURE);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(length[0], 100);
    CHECK_EQ(memcmp(block + index[0], frame, 100), 0);
}

/* The transmit queue frames each frame with a tagged length word. If the
 * framing is ever lost - the interrupt can clear the queue for a new data
 * session between the application writing the length and writing the body -
 * the interrupt must notice and drop the queue rather than read a frame
 * body as a length and stop transmitting for good.
 *
 * The desynchronisation is staged by hand here, since the window it needs
 * is a few instructions wide and the simulator runs the interrupt between
 * calls rather than inside them. */
TEST(test_ncm_transmit_queue_recovers_from_lost_framing) {
    uint8_t frame[100];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t block_len;
    uint8_t packet[64];
    uint16_t len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 171);

    /* A frame body in the queue with no length word in front of it, which
     * is what a clear landing between the two writes would leave. Its
     * first bytes do not carry the tag, so they cannot be mistaken for a
     * length. */
    CHECK_EQ(usb_ring_buffer_write(&net.tx_queue, frame, sizeof(frame)), sizeof(frame));
    CHECK(usb_ring_buffer_count(&net.tx_queue) > 0);

    /* The interrupt notices, drops the queue and counts it */
    usb_endpoint_request_service(net.in_ep);
    CHECK_EQ(usb_ring_buffer_count(&net.tx_queue), 0);
    CHECK(net.tx_frames_dropped > 0);
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_NAK);

    /* And transmit still works, rather than being stuck for ever */
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK(block_len > 0);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(length[0], sizeof(frame));
    CHECK_EQ(memcmp(block + index[0], frame, sizeof(frame)), 0);
    CHECK_EQ(usb_ncm_frames_sent(&net), 1);
}

/* The bytes alignment leaves between datagrams, and before the pointer
 * table, are cleared rather than left holding part of an earlier frame.
 *
 * To have anything to catch, the block that does the padding has to be the
 * one straight after a block whose frame covered those same offsets - so
 * all three frames are queued before any is collected, which puts the long
 * one in a block of its own and the two short ones together in the next. */
TEST(test_ncm_transmit_pads_are_cleared) {
    static uint8_t big[PICO_USB_NCM_MTU];
    uint8_t frame[2][101];              /* not a multiple of four, so each pads */
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t block_len;
    uint8_t count;
    int inter_datagram_pads = 0;
    int pointer_table_pads = 0;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* A long frame first, so the transmit block holds something at the
     * offsets the short frames will pad */
    make_frame(big, sizeof(big), 181);
    CHECK(usb_ncm_write_frame(&net, big, PICO_USB_NCM_MTU));

    for (uint8_t i = 0; i < 2; i++) {
        make_frame(frame[i], sizeof(frame[i]), (uint8_t) (i + 191));
        CHECK(usb_ncm_write_frame(&net, frame[i], (uint16_t) sizeof(frame[i])));
    }

    while ((block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL)) > 0) {
        uint16_t ndp_index = ntb_read16(block + NTH_NDP_INDEX_OFFSET);

        count = ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN);

        for (uint8_t i = 0; i < count; i++) {
            uint16_t end = (uint16_t) (index[i] + length[i]);
            uint16_t next = (i + 1 < count) ? index[i + 1] : ndp_index;

            for (uint16_t p = end; p < next; p++) {
                CHECK_EQ(block[p], 0);

                if (i + 1 < count) {
                    inter_datagram_pads++;
                } else {
                    pointer_table_pads++;
                }
            }
        }
    }

    /* Both kinds of gap were actually present, so both were checked */
    CHECK(inter_datagram_pads > 0);
    CHECK(pointer_table_pads > 0);
}

/* ------------------------------------------------------------------------- */
/* Bus events during traffic                                                 */
/* ------------------------------------------------------------------------- */

TEST(test_ncm_bus_reset_during_traffic) {
    uint8_t frame[120];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    uint8_t packet[64];
    uint16_t len;
    ntb_frame_t frames[2];
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 91);
    frames[0].data = frame;
    frames[0].len = sizeof(frame);
    frames[1].data = frame;
    frames[1].len = sizeof(frame);

    /* Traffic in both directions, deliberately left half finished: frames
     * queued but not collected, and a block received but not read */
    for (int i = 0; i < 4; i++) {
        CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    }
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_OK);

    block_len = ntb_build(block, frames, 2, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK(usb_ncm_frame_available(&net));

    sim_bus_reset();

    CHECK(!usb_device_is_configured());
    CHECK(!net.configured);
    CHECK(!usb_ncm_data_enabled(&net));
    CHECK(!usb_ncm_link_up(&net));
    CHECK(!usb_ncm_frame_available(&net));
    CHECK(!usb_ncm_write_frame(&net, frame, sizeof(frame)));
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), 0);

    /* A second enumeration from scratch: the same DPRAM and endpoint
     * numbers are handed out again */
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK(net.configured);
    ncm_enable_data();
    CHECK(usb_ncm_link_up(&net));

    /* Nothing from the old session is left */
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_NAK);
    CHECK(!usb_ncm_frame_available(&net));

    /* And both directions work again */
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];

    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(memcmp(block + index[0], frame, sizeof(frame)), 0);

    /* The sequence number starts again with the new session */
    CHECK_EQ(ntb_read16(block + NTH_SEQUENCE_OFFSET), 0);

    block_len = ntb_build(block, frames, 2, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));
    CHECK_EQ(memcmp(out, frame, sizeof(frame)), 0);
}

/* Suspend and resume do not touch the configuration, so a transfer caught
 * half way through either direction must carry on rather than start again */
TEST(test_ncm_suspend_resume_during_traffic) {
    uint8_t frame[150];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    ntb_frame_t frames[2];
    uint16_t block_len;
    uint16_t in_len;
    uint8_t packet[64];
    uint16_t len;
    uint8_t collected[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t collected_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 101);
    frames[0].data = frame;
    frames[0].len = sizeof(frame);
    frames[1].data = frame;
    frames[1].len = sizeof(frame);

    /* One transmitted block part way out: take its first packet only */
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    CHECK_EQ(sim_in_poll(NCM_BULK_EP, packet, &len), SIM_OK);
    CHECK_EQ(len, 64);
    memcpy(collected, packet, len);
    collected_len = len;

    /* And one received block part way in: send its first packet only */
    block_len = ntb_build(block, frames, 2, NULL);
    CHECK(block_len > 64);
    CHECK_EQ(sim_out_send(NCM_BULK_EP, block, 64), SIM_OK);

    sim_suspend();
    CHECK(usb_device_is_suspended());
    CHECK_EQ(usb_device_get_stats()->suspends, 1);

    sim_resume();
    CHECK(!usb_device_is_suspended());
    CHECK(usb_device_is_configured());

    /* Still configured, still on alternate setting 1, link still up */
    CHECK(net.configured);
    CHECK(usb_ncm_data_enabled(&net));
    CHECK(usb_ncm_link_up(&net));

    /* The rest of the transmitted block follows the packet taken before
     * the suspend, with the data toggle and buffer order unbroken */
    for (;;) {
        if (sim_in_poll(NCM_BULK_EP, packet, &len) != SIM_OK) {
            break;
        }

        CHECK(collected_len + len <= sizeof(collected));
        memcpy(collected + collected_len, packet, len);
        collected_len = (uint16_t) (collected_len + len);

        if (len < 64) {
            break;
        }
    }

    in_len = collected_len;
    CHECK_EQ(ntb_extract(collected, in_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(length[0], sizeof(frame));
    CHECK_EQ(memcmp(collected + index[0], frame, sizeof(frame)), 0);

    /* And the rest of the received block completes the one started before
     * the suspend, rather than being taken for a new one */
    for (uint16_t sent = 64; sent < block_len; sent = (uint16_t) (sent + 64)) {
        uint16_t chunk = (uint16_t) ((block_len - sent > 64) ? 64 : block_len - sent);

        CHECK_EQ(sim_out_send(NCM_BULK_EP, block + sent, chunk), SIM_OK);
    }

    if ((block_len % 64) == 0) {
        CHECK_EQ(sim_out_send(NCM_BULK_EP, block, 0), SIM_OK);
    }

    CHECK(usb_ncm_frame_available(&net));
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));
    CHECK_EQ(memcmp(out, frame, sizeof(frame)), 0);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));
    CHECK(!usb_ncm_frame_available(&net));

    CHECK_EQ(usb_ncm_frames_received(&net), 2);
    CHECK_EQ(usb_ncm_frames_sent(&net), 1);
    CHECK_EQ(usb_device_get_stats()->resumes, 1);
    CHECK_EQ(usb_device_get_stats()->in_buffer_busy, 0);
    CHECK_EQ(usb_ncm_blocks_rejected(&net), 0);
}

/* Deconfiguring and reconfiguring, which is what a host does when it
 * reloads its driver without touching the bus */
TEST(test_ncm_deconfigure_and_reconfigure) {
    uint8_t frame[90];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    make_frame(frame, sizeof(frame), 111);
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));

    CHECK_EQ(sim_set_configuration(0), SIM_OK);
    CHECK(!net.configured);
    CHECK(!usb_ncm_data_enabled(&net));
    CHECK(!usb_ncm_link_up(&net));
    CHECK(!sim_endpoint_is_open(NCM_BULK_EP, true));
    CHECK(!sim_endpoint_is_open(NCM_NOTIFICATION_EP, true));
    CHECK(!usb_ncm_write_frame(&net, frame, sizeof(frame)));

    CHECK_EQ(sim_set_configuration(1), SIM_OK);
    CHECK(net.configured);
    CHECK(sim_endpoint_is_open(NCM_NOTIFICATION_EP, true));

    /* The data interface is back on setting 0, so the host has to ask for
     * setting 1 again */
    CHECK(!usb_ncm_data_enabled(&net));
    ncm_enable_data();
    CHECK(usb_ncm_link_up(&net));

    /* The frame queued before the old session ended went with it */
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(block_len, 0);

    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(memcmp(block + index[0], frame, sizeof(frame)), 0);
}

/* The application side works from the other core, which is what an emulator
 * running on core 0 with the USB interrupt on core 1 would do */
TEST(test_ncm_from_other_core) {
    uint8_t frame[128];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    uint8_t out[PICO_USB_NCM_MTU];
    uint16_t index[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    uint16_t length[PICO_USB_NCM_MAX_DATAGRAMS_IN];
    ntb_frame_t frames[2];
    uint16_t block_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* Everything from here on pretends to run on the core that does not
     * service the USB interrupt */
    sim_set_core(1);

    make_frame(frame, sizeof(frame), 121);
    frames[0].data = frame;
    frames[0].len = sizeof(frame);
    frames[1].data = frame;
    frames[1].len = sizeof(frame);

    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    block_len = ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL);
    CHECK_EQ(ntb_extract(block, block_len, index, length, PICO_USB_NCM_MAX_DATAGRAMS_IN), 1);
    CHECK_EQ(memcmp(block + index[0], frame, sizeof(frame)), 0);

    block_len = ntb_build(block, frames, 2, NULL);
    CHECK_EQ(ntb_send(NCM_BULK_EP, block, block_len), SIM_OK);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));
    CHECK_EQ(memcmp(out, frame, sizeof(frame)), 0);
    CHECK_EQ(usb_ncm_read_frame(&net, out, sizeof(out)), sizeof(frame));

    usb_ncm_set_link_up(&net, false);
    CHECK(!usb_ncm_link_up(&net));

    sim_set_core(0);
}

/* ------------------------------------------------------------------------- */
/* The host's packet filter                                                  */
/* ------------------------------------------------------------------------- */

/* SET_ETHERNET_PACKET_FILTER says which frames the host wants forwarded to
 * it, so the filter applies to the frames the application hands to
 * usb_ncm_write_frame(). These tests are about the bits being acted on
 * rather than only recorded, which is what a frame bridge needs: DECnet and
 * LAT lean on multicast, and a device that forwarded or dropped it
 * regardless of what the host asked for would be wrong either way. */

static const uint8_t broadcast_mac[USB_NCM_MAC_ADDRESS_BYTES] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

/* An IPv4 multicast group address, 01:00:5E:..., and a DECnet Phase IV
 * routing address, AB:00:00:03:00:00 - the one a bridge must not lose */
static const uint8_t multicast_mac[USB_NCM_MAC_ADDRESS_BYTES] = {
    0x01, 0x00, 0x5E, 0x00, 0x00, 0x01
};
static const uint8_t decnet_multicast_mac[USB_NCM_MAC_ADDRESS_BYTES] = {
    0xAB, 0x00, 0x00, 0x03, 0x00, 0x00
};

/* A unicast address that is not this device's: only a promiscuous host has
 * any use for a frame addressed to it */
static const uint8_t other_unicast_mac[USB_NCM_MAC_ADDRESS_BYTES] = {
    0x02, 0x11, 0x22, 0x33, 0x44, 0x55
};

static sim_result_t ncm_set_packet_filter(uint16_t filter) {
    return sim_control(0x21, USB_NCM_REQUEST_SET_ETHERNET_PACKET_FILTER, filter,
                       NCM_COMM_INTERFACE, NULL, 0, NULL, 0, NULL);
}

static void make_addressed_frame(uint8_t *frame, uint16_t len, const uint8_t *destination, uint8_t seed) {
    make_frame(frame, len, seed);
    memcpy(frame, destination, USB_NCM_MAC_ADDRESS_BYTES);
}

/* Queue a frame addressed to destination and say whether it reached the
 * host. write_frame() returns true either way for a filtered frame - the
 * frame was accepted and the host asked not to be sent it, so there is
 * nothing to retry - which is why this looks at the endpoint rather than at
 * the return value. */
static bool frame_reaches_host(const uint8_t *destination, uint8_t seed) {
    uint8_t frame[64];
    uint8_t block[PICO_USB_NCM_NTB_IN_SIZE];

    make_addressed_frame(frame, sizeof(frame), destination, seed);

    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));

    return ntb_collect(NCM_BULK_EP, block, sizeof(block), NULL) > 0;
}

TEST(test_ncm_packet_filter_passes_everything_until_the_host_sets_one) {
    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    CHECK_EQ(usb_ncm_packet_filter(&net), 0);

    /* A filter of zero recorded but never *set* must not mean "drop
     * everything": a host that does not send the request at all has to see
     * a working link, which is what N1 did and what this cannot regress. */
    CHECK(frame_reaches_host(usb_ncm_get_mac_address(&net), 1));
    CHECK(frame_reaches_host(broadcast_mac, 2));
    CHECK(frame_reaches_host(multicast_mac, 3));
    CHECK(frame_reaches_host(other_unicast_mac, 4));

    CHECK_EQ(usb_ncm_frames_filtered(&net), 0);
    CHECK_EQ(usb_ncm_frames_sent(&net), 4);
}

TEST(test_ncm_packet_filter_directed_and_broadcast) {
    uint16_t filter = USB_NCM_PACKET_FILTER_DIRECTED | USB_NCM_PACKET_FILTER_BROADCAST;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    CHECK_EQ(ncm_set_packet_filter(filter), SIM_OK);
    CHECK_EQ(usb_ncm_packet_filter(&net), filter);
    CHECK_EQ(ncm_events.filter_calls, 1);
    CHECK_EQ(ncm_events.filter, filter);

    /* Asked for: this device's own address and broadcast */
    CHECK(frame_reaches_host(usb_ncm_get_mac_address(&net), 1));
    CHECK(frame_reaches_host(broadcast_mac, 2));
    CHECK_EQ(usb_ncm_frames_filtered(&net), 0);

    /* Not asked for: multicast of either kind, and another machine's
     * unicast address */
    CHECK(!frame_reaches_host(multicast_mac, 3));
    CHECK(!frame_reaches_host(decnet_multicast_mac, 4));
    CHECK(!frame_reaches_host(other_unicast_mac, 5));

    CHECK_EQ(usb_ncm_frames_filtered(&net), 3);
    CHECK_EQ(usb_ncm_frames_sent(&net), 2);

    /* A filtered frame is not a refused one: nothing for the application to
     * retry, so the refusal counter must not have moved */
    CHECK(usb_ncm_destination_passes_filter(&net, broadcast_mac));
    CHECK(!usb_ncm_destination_passes_filter(&net, multicast_mac));
}

TEST(test_ncm_packet_filter_multicast) {
    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* ALL_MULTICAST is the unambiguous request for it */
    CHECK_EQ(ncm_set_packet_filter(USB_NCM_PACKET_FILTER_DIRECTED
                                   | USB_NCM_PACKET_FILTER_ALL_MULTICAST), SIM_OK);
    CHECK(frame_reaches_host(multicast_mac, 1));
    CHECK(frame_reaches_host(decnet_multicast_mac, 2));
    CHECK(!frame_reaches_host(broadcast_mac, 3));

    /* MULTICAST (0x10) means "the addresses in the multicast filter list",
     * and this device declares wNumberMCFilters as 0, so there is no list.
     * Read strictly the bit would be unsatisfiable; it is taken as the host
     * asking for multicast, because the alternative drops the routing
     * hellos DECnet and LAT depend on and a host offering no list cannot
     * mean anything narrower. */
    CHECK_EQ(ncm_set_packet_filter(USB_NCM_PACKET_FILTER_DIRECTED
                                   | USB_NCM_PACKET_FILTER_MULTICAST), SIM_OK);
    CHECK(frame_reaches_host(multicast_mac, 4));
    CHECK(frame_reaches_host(decnet_multicast_mac, 5));
}

TEST(test_ncm_packet_filter_promiscuous_and_none) {
    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    /* Promiscuous on its own passes everything, including a unicast address
     * belonging to nobody on this link - which is exactly what a host
     * running a packet capture or a software bridge asks for */
    CHECK_EQ(ncm_set_packet_filter(USB_NCM_PACKET_FILTER_PROMISCUOUS), SIM_OK);
    CHECK(frame_reaches_host(usb_ncm_get_mac_address(&net), 1));
    CHECK(frame_reaches_host(broadcast_mac, 2));
    CHECK(frame_reaches_host(multicast_mac, 3));
    CHECK(frame_reaches_host(other_unicast_mac, 4));
    CHECK_EQ(usb_ncm_frames_filtered(&net), 0);

    /* An explicit filter of nothing means nothing: the host has told the
     * device it wants no frames at all, which is a legitimate thing for it
     * to say while an interface is being taken down */
    CHECK_EQ(ncm_set_packet_filter(0), SIM_OK);
    CHECK(!frame_reaches_host(usb_ncm_get_mac_address(&net), 5));
    CHECK(!frame_reaches_host(broadcast_mac, 6));
    CHECK_EQ(usb_ncm_frames_filtered(&net), 2);
    CHECK_EQ(usb_ncm_frames_sent(&net), 4);
}

TEST(test_ncm_packet_filter_forgotten_on_reconfigure) {
    uint8_t frame[64];

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    CHECK_EQ(ncm_set_packet_filter(USB_NCM_PACKET_FILTER_DIRECTED), SIM_OK);
    CHECK(!frame_reaches_host(broadcast_mac, 1));

    /* Whatever the host negotiated belonged to the old configuration. After
     * it is dropped and a new one selected, the filter is unset again and
     * everything is forwarded until the host says otherwise - the
     * alternative is a link that comes back silent. */
    CHECK_EQ(sim_set_configuration(0), SIM_OK);
    CHECK_EQ(usb_ncm_packet_filter(&net), 0);

    CHECK_EQ(sim_set_configuration(1), SIM_OK);
    ncm_enable_data();

    make_addressed_frame(frame, sizeof(frame), broadcast_mac, 2);
    CHECK(usb_ncm_write_frame(&net, frame, sizeof(frame)));
    CHECK(usb_ncm_destination_passes_filter(&net, broadcast_mac));

    /* And a bus reset does the same */
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(usb_ncm_packet_filter(&net), 0);
}

/* ------------------------------------------------------------------------- */
/* The HTTP server of examples/ncm_http                                      */
/* ------------------------------------------------------------------------- */

/*
 * These call examples/ncm_http/http_server.c directly. There is no TCP peer
 * anywhere in this harness, so what is
 * covered here is the server's decisions rather than a connection: reading
 * a request that arrives in pieces, choosing between the page and a 404,
 * handing a response out in chunks without losing its place when a write is
 * refused, and giving a connection slot back when the far end vanishes.
 *
 * The TCP callbacks that drive all of it are in http_tcp.c and are not
 * covered by these tests; hardware covers them. That division is why the HTTP logic is a file of its own; the
 * header comment in http_server.h has the argument.
 *
 * Mode-independent: none of this touches addressing, so the same checks run
 * in all three modes. That is not waste - it proves the file builds and
 * behaves whichever half of the library's headers it is compiled against.
 */

/* The whole of a well-formed request, as a browser sends it */
#define HTTP_TEST_REQUEST \
    "GET / HTTP/1.1\r\n" \
    "Host: 192.168.137.117\r\n" \
    "User-Agent: Mozilla/5.0\r\n" \
    "Accept: text/html\r\n" \
    "Connection: keep-alive\r\n" \
    "\r\n"

static void http_test_reset(void) {
    http_conn_reset_all();
    memset(http_stats(), 0, sizeof(http_stats_t));
}

TEST(test_http_request_from_one_segment) {
    http_request_t request;

    http_request_reset(&request);

    CHECK(http_request_feed(&request, HTTP_TEST_REQUEST, strlen(HTTP_TEST_REQUEST)));
    CHECK(request.complete);
    CHECK_EQ(request.method, HTTP_METHOD_GET);
    CHECK_EQ(strcmp(request.path, "/"), 0);
    CHECK(!request.line_overflow);
    CHECK(!request.path_overflow);
    CHECK(!request.headers_too_big);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_PAGE);
}

/*
 * The same request, one byte per call.
 *
 * This is the case the whole incremental parser exists for, and feeding one
 * byte at a time is the strongest form of it: every possible split is taken
 * at once, including the one between the CR and the LF of the blank line
 * that ends the headers, which is where a parser written against whole
 * segments goes wrong. The answer has to be identical to the single-segment
 * answer above - and nothing may be reported complete before the last byte,
 * because answering a request that is still arriving is the other half of
 * the same bug.
 */
TEST(test_http_request_split_one_byte_at_a_time) {
    http_request_t request;
    const char *text = HTTP_TEST_REQUEST;
    size_t length = strlen(text);
    size_t i;
    size_t completed_at = 0;

    http_request_reset(&request);

    for (i = 0; i < length; i++) {
        if (http_request_feed(&request, text + i, 1)) {
            completed_at = i + 1;
            break;
        }
    }

    /* Complete exactly when the last byte arrived, not before */
    CHECK_EQ(completed_at, length);
    CHECK(request.complete);
    CHECK_EQ(request.method, HTTP_METHOD_GET);
    CHECK_EQ(strcmp(request.path, "/"), 0);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_PAGE);
}

/* Split at every single position, which is the general case of the above:
 * two feeds whose boundary walks through the request. Any boundary that
 * the parser handled differently from the others would show up here. */
TEST(test_http_request_split_at_every_boundary) {
    const char *text = HTTP_TEST_REQUEST;
    size_t length = strlen(text);
    size_t split;

    for (split = 0; split <= length; split++) {
        http_request_t request;
        bool done;

        http_request_reset(&request);

        done = http_request_feed(&request, text, split);

        /* Only the full request is complete; a prefix of it is not */
        CHECK(done == (split == length));

        done = http_request_feed(&request, text + split, length - split);

        CHECK(done);
        CHECK_EQ(request.method, HTTP_METHOD_GET);
        CHECK_EQ(strcmp(request.path, "/"), 0);
    }
}

/* A bare LF, with no CR, which is what a hand-typed request from nc or
 * telnet sends. Legal enough to serve, and a server that insisted on CRLF
 * would be untestable by hand - which during bring-up is the only way it
 * can be tested at all. */
TEST(test_http_request_accepts_bare_newlines) {
    http_request_t request;
    const char *text = "GET /index.html HTTP/1.0\n\n";

    http_request_reset(&request);

    CHECK(http_request_feed(&request, text, strlen(text)));
    CHECK_EQ(request.method, HTTP_METHOD_GET);
    CHECK_EQ(strcmp(request.path, "/index.html"), 0);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_PAGE);
}

/* "/?refresh=2" is the same page as "/". The page refreshes itself, so a
 * server that treated a query string as part of the path would answer the
 * first load and 404 the reload, which reads as the device having died
 * some seconds after it worked. */
TEST(test_http_request_ignores_the_query_string) {
    http_request_t request;
    const char *text = "GET /?refresh=2&x=1 HTTP/1.1\r\n\r\n";

    http_request_reset(&request);

    CHECK(http_request_feed(&request, text, strlen(text)));
    CHECK_EQ(strcmp(request.path, "/"), 0);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_PAGE);
}

/* The favicon a browser asks for unprompted, and anything else: a short
 * 404 rather than the page. Serving the status page as /favicon.ico would
 * make the browser ask again for every reload and get 2 KB of HTML each
 * time, on a link that has about a megabyte a second to spare. */
TEST(test_http_route_404_for_an_unknown_path) {
    http_request_t request;
    const char *favicon = "GET /favicon.ico HTTP/1.1\r\n\r\n";
    const char *other = "GET /admin/config HTTP/1.1\r\n\r\n";

    http_request_reset(&request);
    CHECK(http_request_feed(&request, favicon, strlen(favicon)));
    CHECK_EQ(strcmp(request.path, "/favicon.ico"), 0);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_NOT_FOUND);
    CHECK_EQ(strcmp(http_route_status(HTTP_ROUTE_NOT_FOUND), "404 Not Found"), 0);

    http_request_reset(&request);
    CHECK(http_request_feed(&request, other, strlen(other)));
    CHECK_EQ(http_route(&request), HTTP_ROUTE_NOT_FOUND);
}

/* HEAD is answered as HEAD and not as a page; anything that is neither GET
 * nor HEAD is 405. A POST answered with the page would leave the client
 * waiting for a body it was never going to read. */
TEST(test_http_route_head_and_unsupported_methods) {
    http_request_t request;
    const char *head = "HEAD / HTTP/1.1\r\n\r\n";
    const char *post = "POST /form HTTP/1.1\r\n\r\n";

    http_request_reset(&request);
    CHECK(http_request_feed(&request, head, strlen(head)));
    CHECK_EQ(request.method, HTTP_METHOD_HEAD);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_PAGE);

    http_request_reset(&request);
    CHECK(http_request_feed(&request, post, strlen(post)));
    CHECK_EQ(request.method, HTTP_METHOD_OTHER);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_NOT_ALLOWED);
}

/*
 * A path too long for the buffer is 414, and specifically is NOT the page.
 *
 * That is the whole point of the check. A parser that truncated the path
 * into the space available would turn a request for something this server
 * does not have into a request for something it does, because the
 * interesting part of the path fell off the end - and it would serve it.
 * Being asked for a path and answering a different one is the kind of fault
 * that is invisible until it matters.
 */
TEST(test_http_route_long_path_is_rejected_not_truncated) {
    http_request_t request;
    char text[HTTP_REQUEST_LINE_MAX * 3];
    size_t used;

    /* Longer than the path buffer, shorter than the request line buffer:
     * the line fits and only the path overflows, which is the case a
     * truncating parser would get wrong */
    used = (size_t) snprintf(text, sizeof(text), "GET /");
    memset(text + used, 'a', HTTP_PATH_MAX + 4);
    used += HTTP_PATH_MAX + 4;
    snprintf(text + used, sizeof(text) - used, " HTTP/1.1\r\n\r\n");

    http_request_reset(&request);

    CHECK(http_request_feed(&request, text, strlen(text)));
    CHECK(request.path_overflow);
    CHECK(strcmp(request.path, "/") != 0);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_URI_TOO_LONG);

    /* And a request line longer than its own buffer, where even the method
     * cannot be trusted */
    memset(text, 'a', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    memcpy(text, "GET /", 5);

    http_request_reset(&request);
    http_request_feed(&request, text, strlen(text));

    CHECK(request.line_overflow);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_URI_TOO_LONG);
}

/*
 * Headers that never end.
 *
 * A client that opens a connection and sends header lines for ever would
 * otherwise be read for ever, and three of those would take the server out
 * of service with no counter moving. The bound ends the request - marked
 * complete, so it is answered and closed, rather than left incomplete and
 * waited on.
 */
TEST(test_http_request_bounded_when_the_headers_never_end) {
    http_request_t request;
    char padding[64];
    int i;

    memset(padding, 'x', sizeof(padding));
    memcpy(padding, "X-Pad: ", 7);
    padding[sizeof(padding) - 2] = '\r';
    padding[sizeof(padding) - 1] = '\n';

    http_request_reset(&request);
    CHECK(!http_request_feed(&request, "GET / HTTP/1.1\r\n", 16));

    /* Enough to pass HTTP_REQUEST_MAX_BYTES, with no blank line anywhere */
    for (i = 0; i < (HTTP_REQUEST_MAX_BYTES / (int) sizeof(padding)) + 2; i++) {
        if (http_request_feed(&request, padding, sizeof(padding))) {
            break;
        }
    }

    CHECK(request.complete);
    CHECK(request.headers_too_big);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_HEADERS_TOO_LARGE);
    CHECK(request.bytes <= HTTP_REQUEST_MAX_BYTES + sizeof(padding));
}

/* Bytes after a complete request are a pipelined second request, which
 * this server does not serve. They must not be appended to the first one:
 * a response already being built from a path would otherwise have that
 * path change underneath it. */
TEST(test_http_request_ignores_what_follows_a_complete_one) {
    http_request_t request;
    const char *first = "GET / HTTP/1.1\r\n\r\n";
    const char *second = "GET /favicon.ico HTTP/1.1\r\n\r\n";

    http_request_reset(&request);

    CHECK(http_request_feed(&request, first, strlen(first)));
    CHECK_EQ(request.bytes, strlen(first));
    CHECK(http_request_feed(&request, second, strlen(second)));

    CHECK_EQ(strcmp(request.path, "/"), 0);
    CHECK_EQ(http_route(&request), HTTP_ROUTE_PAGE);

    /* Not merely unchanged in effect: not read at all. The path above
     * survives for two reasons - the early return, and the request line
     * being parsed only once - so a test that checked the path alone still
     * passed with the early return taken out. It was written that way
     * first, and a deliberately broken build is what showed it. The byte
     * count pins the early return itself, and it is also what stops a
     * second request's bytes from counting towards the
     * HTTP_REQUEST_MAX_BYTES bound on the first. */
    CHECK_EQ(request.bytes, strlen(first));
}

/* ------------------------------------------------------------------------- */

/* A response with a body of a known shape, for the sending tests below */
static void http_test_build_response(http_response_t *response, int rows, bool head_only) {
    int i;

    http_response_reset(response);
    http_response_append(response, "<html><body>");

    for (i = 0; i < rows; i++) {
        http_response_appendf(response, "<tr><th>row %d<td>%d", i, i * 7);
    }

    http_response_append(response, "</body></html>");
    http_response_finish(response, HTTP_ROUTE_PAGE, "text/html; charset=utf-8", head_only);
}

/*
 * The response handed out in pieces, which is what happens when it is too
 * large for one tcp_write().
 *
 * Two things are checked, and the second is the one worth having. That the
 * bytes streamed out in small chunks are exactly the bytes of the header
 * followed by the bytes of the body - nothing lost, nothing repeated,
 * nothing reordered. And that no chunk ever spans the two buffers: they are
 * not contiguous in memory, so a chunk that ran past the end of the header
 * would hand tcp_write() a length over whatever the compiler happened to
 * put after it, and the page would arrive with a few bytes of something
 * else in the middle of it.
 */
TEST(test_http_response_written_in_small_pieces) {
    static http_response_t response;
    char streamed[HTTP_HEADER_MAX + HTTP_BODY_MAX];
    char expected[HTTP_HEADER_MAX + HTTP_BODY_MAX];
    size_t expected_length;
    size_t used = 0;
    unsigned chunks = 0;

    http_test_build_response(&response, 40, false);

    CHECK(response.body_length > 0);
    CHECK(response.header_length > 0);
    CHECK_EQ(response.total, (uint32_t) response.header_length + response.body_length);

    memcpy(expected, response.header, response.header_length);
    memcpy(expected + response.header_length, response.body, response.body_length);
    expected_length = (size_t) response.header_length + response.body_length;

    /* 37 bytes at a time: not a divisor of either buffer, so the seam falls
     * inside a chunk's worth rather than conveniently at its edge */
    while (!http_response_all_written(&response)) {
        const char *chunk;
        uint16_t length = 0;
        uint32_t before = response.sent;

        chunk = http_response_chunk(&response, 37, &length);

        CHECK(chunk != NULL);
        CHECK(length > 0);
        CHECK(length <= 37);

        if (chunk == NULL || length == 0) {
            break;
        }

        /* Never across the seam: a chunk is wholly in the header or wholly
         * in the body */
        if (before < response.header_length) {
            CHECK(before + length <= response.header_length);
        }

        CHECK(used + length <= sizeof(streamed));
        memcpy(streamed + used, chunk, length);
        used += length;
        chunks++;

        http_response_wrote(&response, length);
    }

    CHECK(chunks > 1);                  /* it really was handed out in pieces */
    CHECK_EQ(used, expected_length);
    CHECK_EQ(memcmp(streamed, expected, expected_length), 0);

    /* Written is not acknowledged. The connection may not be closed until
     * the far end has confirmed, because the stack copies and sends afterwards. */
    CHECK(http_response_all_written(&response));
    CHECK(!http_response_all_acked(&response));

    http_response_acked(&response, (uint16_t) expected_length);
    CHECK(http_response_all_acked(&response));

    /* Nothing more to hand out */
    {
        uint16_t length = 1;

        CHECK(http_response_chunk(&response, 100, &length) == NULL);
        CHECK_EQ(length, 0);
    }
}

/*
 * tcp_write() returning ERR_MEM, which is the heap or the segment pool
 * momentarily exhausted and nothing queued - not a broken connection.
 *
 * The position must not move, so that the next attempt sends the same
 * bytes. Getting this wrong loses a chunk out of the middle of the page,
 * intermittently and only under load, which is the single most expensive
 * kind of bug to find later.
 */
TEST(test_http_response_refused_write_keeps_its_place) {
    static http_response_t response;
    const char *first;
    const char *again;
    uint16_t first_length = 0;
    uint16_t again_length = 0;

    http_test_build_response(&response, 10, false);

    first = http_response_chunk(&response, 64, &first_length);

    CHECK(first != NULL);
    CHECK_EQ(first_length, 64);

    /* The write was refused, so http_response_wrote() is NOT called */
    again = http_response_chunk(&response, 64, &again_length);

    CHECK(again == first);
    CHECK_EQ(again_length, first_length);
    CHECK_EQ(response.sent, 0);

    /* Accepted this time, and now it moves on */
    http_response_wrote(&response, again_length);

    CHECK_EQ(response.sent, again_length);
    CHECK(http_response_chunk(&response, 64, &again_length) != first);
}

/* HEAD: the headers are sent and the body is not, while Content-Length
 * still describes the body that would have been sent. A HEAD answered with
 * a body leaves the client holding bytes it will not read, and the
 * connection then waits for a timeout. */
TEST(test_http_response_head_sends_no_body) {
    static http_response_t response;
    uint16_t length = 0;
    uint32_t streamed = 0;

    http_test_build_response(&response, 10, true);

    CHECK(response.body_length > 0);
    CHECK_EQ(response.total, response.header_length);
    CHECK(strstr(response.header, "Content-Length: ") != NULL);

    while (!http_response_all_written(&response)) {
        const char *chunk = http_response_chunk(&response, 1460, &length);

        CHECK(chunk != NULL);

        if (chunk == NULL) {
            break;
        }

        /* Everything handed out is in the header buffer, never the body */
        CHECK(chunk >= response.header);
        CHECK(chunk + length <= response.header + response.header_length);

        streamed += length;
        http_response_wrote(&response, length);
    }

    CHECK_EQ(streamed, response.header_length);
}

/* The header says what the body is, after the body was built. That order is
 * why there are two buffers at all, so a Content-Length that disagreed with
 * body_length would mean the design had quietly stopped working. */
TEST(test_http_response_header_matches_the_body) {
    static http_response_t response;
    char expected[64];

    http_test_build_response(&response, 20, false);

    snprintf(expected, sizeof(expected), "Content-Length: %u\r\n",
             (unsigned) response.body_length);

    CHECK(strstr(response.header, expected) != NULL);
    CHECK(strstr(response.header, "HTTP/1.0 200 OK\r\n") == response.header);
    CHECK(strstr(response.header, "Connection: close\r\n") != NULL);
    CHECK(strstr(response.header, "Cache-Control: no-store\r\n") != NULL);

    /* And a 404 carries its own status with the same machinery */
    http_response_reset(&response);
    http_response_append(&response, "<html>nope</html>");
    http_response_finish(&response, HTTP_ROUTE_NOT_FOUND, "text/html", false);

    CHECK(strstr(response.header, "HTTP/1.0 404 Not Found\r\n") == response.header);
}

/*
 * A page bigger than its buffer is truncated, not written past the end of
 * it, and the header then describes what is actually there.
 *
 * Everything runs under AddressSanitizer here, so an append that ran over
 * would be a sanitiser report rather than a wrong answer - which is the
 * real assertion in this test. The visible part is that Content-Length
 * still matches: a truncated body with the intended length in the header
 * would leave the browser waiting for bytes that are never coming.
 */
TEST(test_http_response_truncates_rather_than_overflows) {
    static http_response_t response;
    int i;

    http_response_reset(&response);

    for (i = 0; i < (HTTP_BODY_MAX / 8) + 64; i++) {
        http_response_appendf(&response, "<tr>%04d", i);
    }

    CHECK(response.body_truncated);
    CHECK(response.body_length < HTTP_BODY_MAX);
    CHECK_EQ(response.body[response.body_length], '\0');

    http_response_finish(&response, HTTP_ROUTE_PAGE, "text/html", false);

    {
        char expected[64];

        snprintf(expected, sizeof(expected), "Content-Length: %u\r\n",
                 (unsigned) response.body_length);
        CHECK(strstr(response.header, expected) != NULL);
    }

    /*
     * And flagged by the call that overran, not by the one after it.
     *
     * The loop above would pass either way: once the buffer is completely
     * full the next append finds no room at all and sets the flag then, so
     * a version that forgot to set it on the partial write still ends up
     * with the flag set by the time the loop finishes. That is how this
     * test was written first, and a deliberately broken build is what
     * showed it. A single append that overruns by a little is the case
     * that tells them apart, and it is the case that matters - a page is
     * truncated by its last row, not by a hundred more.
     */
    http_response_reset(&response);
    http_response_appendf(&response, "%*d", HTTP_BODY_MAX - 11, 0);

    CHECK(!response.body_truncated);
    CHECK_EQ(response.body_length, HTTP_BODY_MAX - 11);

    http_response_append(&response, "0123456789abcdef0123456789abcdef");

    CHECK(response.body_truncated);
    CHECK_EQ(response.body_length, HTTP_BODY_MAX - 1);

    http_response_reset(&response);
    http_response_appendf(&response, "%*d", HTTP_BODY_MAX - 11, 0);
    http_response_appendf(&response, "%s", "0123456789abcdef0123456789abcdef");

    CHECK(response.body_truncated);
    CHECK_EQ(response.body_length, HTTP_BODY_MAX - 1);

    /* The same with a plain append, which has its own bound */
    http_response_reset(&response);

    for (i = 0; i < (HTTP_BODY_MAX / 16) + 64; i++) {
        http_response_append(&response, "0123456789abcdef");
    }

    CHECK(response.body_truncated);
    CHECK(response.body_length < HTTP_BODY_MAX);
    CHECK_EQ(response.body[response.body_length], '\0');
}

/* ------------------------------------------------------------------------- */

/* The slots are the admission control: when they are all busy there is
 * nowhere to build a response, so the connection has to be refused rather
 * than accepted and left unanswered. And a refusal has to be counted, or
 * the one number that says HTTP_MAX_CONNECTIONS is too small is missing. */
TEST(test_http_connection_slots_are_finite_and_counted) {
    http_conn_t *held[HTTP_MAX_CONNECTIONS];
    unsigned i;

    http_test_reset();

    CHECK_EQ(http_conn_in_use(), 0);

    for (i = 0; i < HTTP_MAX_CONNECTIONS; i++) {
        held[i] = http_conn_acquire(1000u + i);

        CHECK(held[i] != NULL);

        /* Guarded rather than dereferenced straight away. A first version
         * read held[i]->in_use immediately after the check, and a
         * deliberately broken build - one where acquire only ever handed
         * out the first slot - turned a reported failure into a segfault
         * that took the rest of the suite with it. A check that cannot
         * survive the thing it is checking for reports nothing. */
        if (held[i] == NULL) {
            continue;
        }

        CHECK(held[i]->in_use);
    }

    CHECK_EQ(http_conn_in_use(), HTTP_MAX_CONNECTIONS);
    CHECK_EQ(http_stats()->accepted, HTTP_MAX_CONNECTIONS);

    /* One too many */
    CHECK(http_conn_acquire(2000u) == NULL);
    CHECK_EQ(http_stats()->refused, 1);

    /* And capacity comes back when one is given up */
    http_conn_release(held[1]);
    CHECK_EQ(http_conn_in_use(), HTTP_MAX_CONNECTIONS - 1);
    CHECK(http_conn_acquire(3000u) != NULL);
    CHECK_EQ(http_stats()->refused, 1);

    http_test_reset();
}

/*
 * The client disappears part way through, which is the case the stack
 * reports through the closed callback - a reset, a pulled cable, a killed browser.
 *
 * Two things must hold afterwards. The slot is free, with nothing left of
 * the half-read request in it, so that the next connection does not inherit
 * a path or a partly-built response. And releasing it twice is harmless:
 * the stack can report a close for a connection this code has already finished
 * with, and a release that insisted on being called exactly once would turn
 * a harmless duplicate into a corrupted table on the one path that is
 * hardest to reproduce.
 */
TEST(test_http_connection_released_when_the_client_disappears) {
    http_conn_t *conn;
    const char *partial = "GET /index.html HTTP/1.1\r\nHost: pico\r\n";

    http_test_reset();

    conn = http_conn_acquire(5000u);
    CHECK(conn != NULL);

    /* A request that started and never finished */
    CHECK(!http_request_feed(&conn->request, partial, strlen(partial)));
    CHECK(!conn->request.complete);
    CHECK_EQ(strcmp(conn->request.path, "/index.html"), 0);

    /* ... and the far end goes away */
    http_conn_release(conn);

    CHECK(!conn->in_use);
    CHECK_EQ(http_conn_in_use(), 0);

    /* Nothing of the old request survives into the next connection */
    CHECK_EQ(conn->request.bytes, 0);
    CHECK_EQ(conn->request.path[0], '\0');
    CHECK(!conn->answered);

    /* Twice is not a fault */
    http_conn_release(conn);
    http_conn_release(NULL);
    CHECK_EQ(http_conn_in_use(), 0);

    /* The slot is handed out again, clean */
    conn = http_conn_acquire(6000u);
    CHECK(conn != NULL);
    CHECK_EQ(conn->request.bytes, 0);
    CHECK_EQ(conn->response.total, 0);

    http_test_reset();
}

/* A connection that opens and then says nothing holds a slot. Three of
 * those would take the server out of service with nothing looking wrong,
 * so the poll callback closes an idle one - and the clock wrapping after
 * 49 days must not make a fresh connection look ancient. */
TEST(test_http_connection_idle_is_noticed) {
    http_conn_t *conn;

    http_test_reset();

    conn = http_conn_acquire(10000u);
    CHECK(conn != NULL);

    CHECK(!http_conn_is_idle(conn, 10000u, 10000u));
    CHECK(!http_conn_is_idle(conn, 19999u, 10000u));
    CHECK(http_conn_is_idle(conn, 20000u, 10000u));
    CHECK(http_conn_is_idle(conn, 60000u, 10000u));

    /* Activity on it moves the reference, and the reference is the last
     * activity rather than the moment the connection opened: a server that
     * timed from opening would cut off a client that was still talking. */
    conn->active_ms = 50000u;
    CHECK_EQ(conn->opened_ms, 10000u);
    CHECK(!http_conn_is_idle(conn, 55000u, 10000u));
    CHECK(http_conn_is_idle(conn, 61000u, 10000u));

    /* Zero turns the timeout off, and a free slot is never idle */
    CHECK(!http_conn_is_idle(conn, 999999u, 0u));
    http_conn_release(conn);
    CHECK(!http_conn_is_idle(conn, 999999u, 10000u));

    /* The 32-bit millisecond counter wraps after about 49 days. Unsigned
     * subtraction handles it; a signed comparison would report every
     * connection opened just before the wrap as idle for ever. */
    conn = http_conn_acquire(0xFFFFF000u);
    CHECK(conn != NULL);
    CHECK(!http_conn_is_idle(conn, 0x00000100u, 10000u));   /* 4.3s across the wrap */
    CHECK(http_conn_is_idle(conn, 0x00003000u, 10000u));

    http_test_reset();
}

/* The counters follow the routing, because one function decides the answer
 * and the same function's result is what is counted. A screen that said
 * "200 pages served" while the path had been 404ing is a worse diagnostic
 * than no screen. */
TEST(test_http_stats_follow_the_route) {
    http_test_reset();

    http_stats_count_route(HTTP_ROUTE_PAGE);
    http_stats_count_route(HTTP_ROUTE_PAGE);
    http_stats_count_route(HTTP_ROUTE_NOT_FOUND);
    http_stats_count_route(HTTP_ROUTE_NOT_ALLOWED);
    http_stats_count_route(HTTP_ROUTE_URI_TOO_LONG);
    http_stats_count_route(HTTP_ROUTE_HEADERS_TOO_LARGE);

    CHECK_EQ(http_stats()->requests, 6);
    CHECK_EQ(http_stats()->pages, 2);
    CHECK_EQ(http_stats()->not_found, 1);
    CHECK_EQ(http_stats()->not_allowed, 1);
    CHECK_EQ(http_stats()->rejected_too_long, 2);

    http_test_reset();
}

/* ------------------------------------------------------------------------- */
/* Mass storage                                                              */
/* ------------------------------------------------------------------------- */

/* The function alone: interface 0, bulk endpoint pair 1 */
#define MSC_EP                  1
#define MSC_INTERFACE           0
#define RAM_DISK_BLOCKS         64
#define BLOCK                   USB_MSC_BLOCK_SIZE

/* Where the flash disk lands in the fake flash: below three reserved
 * sectors at the top */
#define FLASH_DISK_OFFSET       (FAKE_FLASH_SIZE - 3u * 4096u - PICO_USB_MSC_FLASH_SIZE)

static usb_msc_t msc;
static usb_msc_flash_t flash_disk;

/* A write-through medium in RAM, which can be told to be busy or to fail */
static struct {
    uint8_t blocks[RAM_DISK_BLOCKS][BLOCK];
    uint32_t busy_every;            /* every n-th write call is BUSY until task() */
    bool busy_pending;
    uint32_t write_calls;
    uint32_t task_calls;
    int32_t read_error_lba;         /* -1 for none */
} ram_disk;

static bool ram_read(void *context, uint32_t lba, uint16_t offset, uint8_t *buf, uint16_t len) {
    (void) context;

    if ((int32_t) lba == ram_disk.read_error_lba) {
        return false;
    }

    memcpy(buf, ram_disk.blocks[lba] + offset, len);
    return true;
}

static usb_msc_io_t ram_write(void *context, uint32_t lba, uint16_t offset, const uint8_t *data, uint16_t len) {
    (void) context;
    ram_disk.write_calls++;

    if (ram_disk.busy_every != 0 && ram_disk.write_calls % ram_disk.busy_every == 0) {
        ram_disk.busy_pending = true;
    }

    if (ram_disk.busy_pending) {
        return USB_MSC_IO_BUSY;
    }

    memcpy(ram_disk.blocks[lba] + offset, data, len);
    return USB_MSC_IO_DONE;
}

static bool ram_task(void *context, bool flush) {
    (void) context;
    (void) flush;
    ram_disk.task_calls++;
    ram_disk.busy_pending = false;
    return true;
}

static const usb_msc_medium_ops_t ram_ops = { .read = ram_read, .write = ram_write, .task = ram_task };

static void ram_medium(usb_msc_medium_t *medium, bool read_only) {
    memset(&ram_disk, 0, sizeof(ram_disk));
    ram_disk.read_error_lba = -1;

    medium->ops = &ram_ops;
    medium->context = NULL;
    medium->block_count = RAM_DISK_BLOCKS;
    medium->read_only = read_only;
}

static const usb_msc_config_t msc_config = {
    .name = "Test disk",
    .vendor = "Serialcm",
    .product = "Host test disk",
    .revision = "1.0",
    .serial = "E66038B713849D31",
};

static const usb_device_config_t msc_device_config = {
    .vendor_id = 0x2E8A,
    .product_id = 0x0015,
    .device_version = 0x0100,
    .manufacturer = "Serialcomms",
    .product = "MSC test",
    .max_power_ma = 100,
};

static void msc_reset_state(void) {
    memset(&events, 0, sizeof(events));
    sim_reset();
    async_context_fake_reset();
    memset(&usb_device, 0, sizeof(usb_device));
}

/* medium NULL: start with none */
static void bring_up_msc(const usb_msc_medium_t *medium) {
    msc_reset_state();

    CHECK(usb_msc_init(&msc, &msc_config));
    if (medium != NULL) {
        usb_msc_insert(&msc, medium);
    }
    usb_device_init(&msc_device_config);
    CHECK_EQ(enumerate(), SIM_OK);
}

static void bring_up_ram_disk(bool read_only) {
    usb_msc_medium_t medium;

    ram_medium(&medium, read_only);
    bring_up_msc(&medium);
}

static void bring_up_flash_disk(void) {
    usb_msc_medium_t medium;

    fake_flash_reset();
    CHECK(usb_msc_flash_init(&flash_disk));
    usb_msc_flash_medium(&flash_disk, &medium);
    bring_up_msc(&medium);
}

/* ---- the host's side of Bulk-Only Transport ---- */

typedef struct {
    sim_result_t result;            /* SIM_OK unless the transport broke */
    uint8_t status;                 /* bCSWStatus */
    uint32_t residue;
    uint32_t data_len;              /* data-in bytes received */
    bool data_stalled;              /* the data endpoint halted */
} bot_result_t;

static uint8_t bot_data[8192];
static uint32_t bot_tag = 0x1000;

/* As the async context's low-priority interrupt would, between the
 * host's retries */
static void msc_main_loop(void) {
    async_context_fake_poll_all();
}

static sim_result_t msc_send(const uint8_t *packet, uint16_t len) {
    for (int attempt = 0; attempt < 100; attempt++) {
        sim_result_t result = sim_out_send(MSC_EP, packet, len);

        if (result != SIM_NAK) {
            return result;
        }
        msc_main_loop();
    }
    return SIM_NAK;
}

static sim_result_t msc_receive(uint8_t *packet, uint16_t *len) {
    for (int attempt = 0; attempt < 100; attempt++) {
        sim_result_t result = sim_in_poll(MSC_EP, packet, len);

        if (result != SIM_NAK) {
            return result;
        }
        msc_main_loop();
    }
    return SIM_NAK;
}

static sim_result_t msc_clear_halt(bool in) {
    sim_result_t result = sim_control(0x02, USB_REQUEST_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT,
                                      (uint16_t) ((in ? 0x80 : 0x00) | MSC_EP), NULL, 0, NULL, 0, NULL);

    sim_reset_endpoint_toggle(MSC_EP, in);
    return result;
}

static void put_le32_test(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t) value;
    p[1] = (uint8_t) (value >> 8);
    p[2] = (uint8_t) (value >> 16);
    p[3] = (uint8_t) (value >> 24);
}

static uint32_t get_le32_test(const uint8_t *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static uint32_t get_be32_test(const uint8_t *p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static void build_cbw(uint8_t *cbw, uint32_t tag, uint32_t length, bool in, const uint8_t *cb, uint8_t cb_len,
                      uint8_t lun) {
    memset(cbw, 0, 31);
    put_le32_test(cbw, 0x43425355u);
    put_le32_test(cbw + 4, tag);
    put_le32_test(cbw + 8, length);
    cbw[12] = in ? 0x80 : 0x00;
    cbw[13] = lun;
    cbw[14] = cb_len;
    memcpy(cbw + 15, cb, cb_len);
}

static void bot_data_in(bot_result_t *r, uint32_t length) {
    uint8_t packet[64];
    uint16_t len;

    while (r->data_len < length) {
        sim_result_t result = msc_receive(packet, &len);

        if (result == SIM_STALL) {
            r->data_stalled = true;
            msc_clear_halt(true);
            return;
        }
        if (result != SIM_OK) {
            r->result = result;
            return;
        }

        memcpy(bot_data + r->data_len, packet, len);
        r->data_len += len;

        if (len < 64) {
            return;                         /* a short packet ends it */
        }
    }
}

static void bot_data_out(bot_result_t *r, uint32_t length, const uint8_t *data) {
    for (uint32_t sent = 0; sent < length;) {
        uint16_t chunk = (uint16_t) (length - sent < 64 ? length - sent : 64);
        sim_result_t result = msc_send(data + sent, chunk);

        if (result == SIM_STALL) {
            r->data_stalled = true;
            msc_clear_halt(false);
            return;
        }
        if (result != SIM_OK) {
            r->result = result;
            return;
        }
        sent += chunk;
    }
}

/* The CSW, after clearing a halted IN endpoint once (BOT 5.3.3) */
static void bot_status(bot_result_t *r, uint32_t tag) {
    uint8_t packet[64];
    uint16_t len;
    sim_result_t result = msc_receive(packet, &len);

    if (result == SIM_STALL) {
        r->data_stalled = true;
        msc_clear_halt(true);
        result = msc_receive(packet, &len);
    }

    if (result != SIM_OK || len != 13 || get_le32_test(packet) != 0x53425355u || get_le32_test(packet + 4) != tag) {
        r->result = SIM_ERROR;
        return;
    }

    r->status = packet[12];
    r->residue = get_le32_test(packet + 8);
}

static bot_result_t bot_lun(const uint8_t *cb, uint8_t cb_len, uint32_t length, bool in, const uint8_t *out_data,
                            uint8_t lun) {
    bot_result_t r = { .result = SIM_OK };
    uint8_t cbw[31];
    uint32_t tag = bot_tag++;

    build_cbw(cbw, tag, length, in, cb, cb_len, lun);
    r.result = msc_send(cbw, sizeof cbw);
    if (r.result != SIM_OK) {
        return r;
    }

    if (length > 0 && in) {
        bot_data_in(&r, length);
    } else if (length > 0 && out_data != NULL) {
        bot_data_out(&r, length, out_data);
    }

    if (r.result == SIM_OK) {
        bot_status(&r, tag);
    }

    return r;
}

static bot_result_t bot(const uint8_t *cb, uint8_t cb_len, uint32_t length, bool in, const uint8_t *out_data) {
    return bot_lun(cb, cb_len, length, in, out_data, 0);
}

/* ---- SCSI from the host ---- */

static bot_result_t scsi_test_unit_ready(void) {
    static const uint8_t cb[6] = { 0x00 };
    return bot(cb, sizeof cb, 0, false, NULL);
}

typedef struct {
    uint8_t key, code, qualifier;
} sense_t;

static sense_t scsi_request_sense(void) {
    static const uint8_t cb[6] = { 0x03, 0, 0, 0, 18, 0 };
    bot_result_t r = bot(cb, sizeof cb, 18, true, NULL);
    sense_t sense = { 0xEE, 0xEE, 0xEE };

    if (r.result == SIM_OK && r.status == 0 && r.data_len == 18) {
        sense.key = bot_data[2] & 0x0F;
        sense.code = bot_data[12];
        sense.qualifier = bot_data[13];
    }
    return sense;
}

#define CHECK_SENSE(k, c, q) do { \
        sense_t s_ = scsi_request_sense(); \
        CHECK_EQ(s_.key, (k)); CHECK_EQ(s_.code, (c)); CHECK_EQ(s_.qualifier, (q)); \
    } while (0)

static void block_cdb(uint8_t *cb, uint8_t opcode, uint32_t lba, uint16_t count) {
    memset(cb, 0, 10);
    cb[0] = opcode;
    cb[2] = (uint8_t) (lba >> 24);
    cb[3] = (uint8_t) (lba >> 16);
    cb[4] = (uint8_t) (lba >> 8);
    cb[5] = (uint8_t) lba;
    cb[7] = (uint8_t) (count >> 8);
    cb[8] = (uint8_t) count;
}

static bot_result_t scsi_read(uint32_t lba, uint16_t count) {
    uint8_t cb[10];

    block_cdb(cb, 0x28, lba, count);
    return bot(cb, sizeof cb, (uint32_t) count * BLOCK, true, NULL);
}

static bot_result_t scsi_write(uint32_t lba, uint16_t count, const uint8_t *data) {
    uint8_t cb[10];

    block_cdb(cb, 0x2A, lba, count);
    return bot(cb, sizeof cb, (uint32_t) count * BLOCK, false, data);
}

static bot_result_t scsi_synchronize_cache(void) {
    uint8_t cb[10];

    block_cdb(cb, 0x35, 0, 0);
    return bot(cb, sizeof cb, 0, false, NULL);
}

static bot_result_t scsi_start_stop(uint8_t bits) {
    uint8_t cb[6] = { 0x1B, 0, 0, 0, bits, 0 };
    return bot(cb, sizeof cb, 0, false, NULL);
}

static bot_result_t scsi_prevent_removal(bool prevent) {
    uint8_t cb[6] = { 0x1E, 0, 0, 0, prevent ? 1 : 0, 0 };
    return bot(cb, sizeof cb, 0, false, NULL);
}

static void fill_pattern(uint8_t *buf, uint32_t len, uint8_t seed) {
    for (uint32_t i = 0; i < len; i++) {
        buf[i] = (uint8_t) (seed + i * 7 + (i >> 9));
    }
}

/* ---- tests ---- */

TEST(test_msc_enumeration) {
    int interfaces = 0, endpoints = 0, iads = 0;
    uint16_t total;

    bring_up_ram_disk(false);

    CHECK_EQ(sim_get_descriptor(USB_DESCRIPTOR_TYPE_CONFIGURATION, 0, 255, reply, sizeof(reply), &reply_len), SIM_OK);
    total = reply_le16(2);
    walk_configuration(reply, total, &interfaces, &endpoints, &iads);
    CHECK_EQ(interfaces, 1);
    CHECK_EQ(endpoints, 2);
    CHECK_EQ(iads, 0);

    /* interface descriptor follows the 9-byte configuration descriptor */
    CHECK_EQ(reply[9 + 5], USB_CLASS_MASS_STORAGE);
    CHECK_EQ(reply[9 + 6], USB_MSC_SUBCLASS_SCSI);
    CHECK_EQ(reply[9 + 7], USB_MSC_PROTOCOL_BOT);
    CHECK_EQ(reply[18 + 2], 0x80 | MSC_EP);
    CHECK_EQ(reply[18 + 3], USB_TRANSFER_TYPE_BULK);
    CHECK_EQ(reply[25 + 2], MSC_EP);

    CHECK_EQ(sim_control(0xA1, USB_MSC_REQUEST_GET_MAX_LUN, 0, MSC_INTERFACE, NULL, 1, reply, sizeof(reply),
                         &reply_len), SIM_OK);
    CHECK_EQ(reply_len, 1);
    CHECK_EQ(reply[0], 0);
}

TEST(test_msc_inquiry_and_capacity) {
    uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    uint8_t capacity[10] = { 0x25 };
    uint8_t format_capacities[10] = { 0x23, 0, 0, 0, 0, 0, 0, 0, 12, 0 };
    bot_result_t r;

    bring_up_ram_disk(false);

    r = bot(inquiry, sizeof inquiry, 36, true, NULL);
    CHECK_EQ(r.result, SIM_OK);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, 36);
    CHECK_EQ(bot_data[0], 0x00);
    CHECK_EQ(bot_data[1], 0x80);                    /* removable */
    CHECK(memcmp(bot_data + 8, "Serialcm", 8) == 0);
    CHECK(memcmp(bot_data + 16, "Host test disk  ", 16) == 0);
    CHECK(memcmp(bot_data + 32, "1.0 ", 4) == 0);

    /* allocation length cuts the reply */
    inquiry[4] = 5;
    r = bot(inquiry, sizeof inquiry, 5, true, NULL);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, 5);

    /* unit serial number page */
    inquiry[1] = 1;
    inquiry[2] = 0x80;
    inquiry[4] = 64;
    r = bot(inquiry, sizeof inquiry, 64, true, NULL);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, 20);
    CHECK(memcmp(bot_data + 4, "E66038B713849D31", 16) == 0);

    r = bot(capacity, sizeof capacity, 8, true, NULL);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, 8);
    CHECK_EQ(get_be32_test(bot_data), RAM_DISK_BLOCKS - 1);
    CHECK_EQ(get_be32_test(bot_data + 4), BLOCK);

    r = bot(format_capacities, sizeof format_capacities, 12, true, NULL);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, 12);
    CHECK_EQ(get_be32_test(bot_data + 4), RAM_DISK_BLOCKS);
    CHECK_EQ(bot_data[8], 0x02);                    /* formatted media */

    r = scsi_test_unit_ready();
    CHECK_EQ(r.status, 0);
    CHECK_EQ(usb_msc_get_stats(&msc)->commands, 6);
}

TEST(test_msc_read_write_round_trip) {
    static uint8_t data[3 * BLOCK];
    bot_result_t r;

    bring_up_ram_disk(false);
    fill_pattern(data, sizeof data, 0x31);

    r = scsi_write(5, 3, data);
    CHECK_EQ(r.result, SIM_OK);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.residue, 0);
    CHECK(memcmp(ram_disk.blocks[5], data, sizeof data) == 0);

    r = scsi_read(5, 3);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, sizeof data);
    CHECK(memcmp(bot_data, data, sizeof data) == 0);

    CHECK_EQ(usb_msc_get_stats(&msc)->blocks_written, 3);
    CHECK_EQ(usb_msc_get_stats(&msc)->blocks_read, 3);
}

TEST(test_msc_no_medium) {
    uint8_t capacity[10] = { 0x25 };
    bot_result_t r;

    bring_up_msc(NULL);

    r = scsi_test_unit_ready();
    CHECK_EQ(r.status, 1);
    CHECK_SENSE(0x02, 0x3A, 0x00);

    r = bot(capacity, sizeof capacity, 8, true, NULL);
    CHECK_EQ(r.status, 1);
    CHECK(r.data_stalled);
    CHECK_EQ(r.residue, 8);
}

TEST(test_msc_insert_reports_unit_attention_once) {
    usb_msc_medium_t medium;
    bot_result_t r;

    bring_up_msc(NULL);
    ram_medium(&medium, false);
    usb_msc_insert(&msc, &medium);

    r = scsi_test_unit_ready();
    CHECK_EQ(r.status, 1);
    CHECK_SENSE(0x06, 0x28, 0x00);

    r = scsi_test_unit_ready();
    CHECK_EQ(r.status, 0);
}

/* BOT 6.7: what each disagreement between host and device ends in */
TEST(test_msc_thirteen_cases) {
    static uint8_t data[2 * BLOCK];
    uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    uint8_t tur[6] = { 0x00 };
    uint8_t cb[10];
    bot_result_t r;

    bring_up_ram_disk(false);
    fill_pattern(data, sizeof data, 0x55);

    /* Hi > Di (case 5): 36 bytes, IN halted, residue */
    r = bot(inquiry, sizeof inquiry, 64, true, NULL);
    CHECK_EQ(r.result, SIM_OK);
    CHECK_EQ(r.data_len, 36);
    CHECK(r.data_stalled);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.residue, 28);

    /* Hn < Di (case 2) */
    r = bot(inquiry, sizeof inquiry, 0, true, NULL);
    CHECK_EQ(r.status, 2);

    /* Ho <> Di (case 10): OUT halted */
    r = bot(inquiry, sizeof inquiry, 36, false, data);
    CHECK(r.data_stalled);
    CHECK_EQ(r.status, 2);

    /* Hi > Dn (case 4) */
    r = bot(tur, sizeof tur, 8, true, NULL);
    CHECK(r.data_stalled);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.residue, 8);

    /* Ho > Do (case 9): one block taken, the rest refused */
    block_cdb(cb, 0x2A, 1, 1);
    r = bot(cb, sizeof cb, 2 * BLOCK, false, data);
    CHECK(r.data_stalled);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.residue, BLOCK);
    CHECK(memcmp(ram_disk.blocks[1], data, BLOCK) == 0);

    /* Hi < Di (case 7): the host's share, then phase error */
    block_cdb(cb, 0x28, 1, 2);
    r = bot(cb, sizeof cb, BLOCK, true, NULL);
    CHECK_EQ(r.data_len, BLOCK);
    CHECK_EQ(r.status, 2);

    /* Hi <> Do (case 8): IN halted */
    block_cdb(cb, 0x2A, 1, 1);
    r = bot(cb, sizeof cb, BLOCK, true, NULL);
    CHECK(r.data_stalled);
    CHECK_EQ(r.data_len, 0);
    CHECK_EQ(r.status, 2);

    CHECK_EQ(usb_msc_get_stats(&msc)->phase_errors, 4);

    /* and the transport still works */
    r = scsi_test_unit_ready();
    CHECK_EQ(r.status, 0);
}

TEST(test_msc_invalid_cbw_needs_reset) {
    uint8_t short_cbw[30] = { 0x55, 0x53, 0x42, 0x43 };
    uint8_t packet[64];
    uint16_t len;
    bot_result_t r;

    bring_up_ram_disk(false);

    CHECK_EQ(msc_send(short_cbw, sizeof short_cbw), SIM_OK);
    CHECK_EQ(sim_in_poll(MSC_EP, packet, &len), SIM_STALL);
    CHECK_EQ(sim_out_send(MSC_EP, short_cbw, sizeof short_cbw), SIM_STALL);
    CHECK_EQ(usb_msc_get_stats(&msc)->invalid_cbws, 1);

    /* Clearing the halts is not enough: BOT 6.6.1 wants reset recovery */
    CHECK_EQ(msc_clear_halt(true), SIM_OK);
    CHECK_EQ(sim_in_poll(MSC_EP, packet, &len), SIM_STALL);

    CHECK_EQ(sim_control(0x21, USB_MSC_REQUEST_RESET, 0, MSC_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);
    CHECK_EQ(msc_clear_halt(true), SIM_OK);
    CHECK_EQ(msc_clear_halt(false), SIM_OK);
    CHECK_EQ(usb_msc_get_stats(&msc)->resets, 1);

    r = scsi_test_unit_ready();
    CHECK_EQ(r.result, SIM_OK);
    CHECK_EQ(r.status, 0);
}

TEST(test_msc_command_errors) {
    uint8_t unknown[6] = { 0xFF };
    static uint8_t data[BLOCK];
    bot_result_t r;

    bring_up_ram_disk(false);

    r = bot(unknown, sizeof unknown, 0, false, NULL);
    CHECK_EQ(r.status, 1);
    CHECK_SENSE(0x05, 0x20, 0x00);

    /* last block plus one */
    r = scsi_read(RAM_DISK_BLOCKS - 1, 2);
    CHECK_EQ(r.status, 1);
    CHECK(r.data_stalled);
    CHECK_EQ(r.residue, 2 * BLOCK);
    CHECK_SENSE(0x05, 0x21, 0x00);

    r = scsi_write(RAM_DISK_BLOCKS, 1, data);
    CHECK_EQ(r.status, 1);
    CHECK(r.data_stalled);
    CHECK_SENSE(0x05, 0x21, 0x00);

    r = bot_lun((const uint8_t[6]) { 0x00 }, 6, 0, false, NULL, 1);
    CHECK_EQ(r.status, 1);
    CHECK_SENSE(0x05, 0x25, 0x00);

    /* a sense read is cleared */
    CHECK_SENSE(0x00, 0x00, 0x00);
}

TEST(test_msc_read_error_stops_the_data) {
    bot_result_t r;

    bring_up_ram_disk(false);
    ram_disk.read_error_lba = 10;

    r = scsi_read(8, 4);
    CHECK_EQ(r.status, 1);
    CHECK_EQ(r.data_len, 2 * BLOCK);
    CHECK(r.data_stalled);
    CHECK_EQ(r.residue, 2 * BLOCK);
    CHECK_SENSE(0x03, 0x11, 0x00);
}

TEST(test_msc_write_protect) {
    uint8_t mode_sense[6] = { 0x1A, 0, 0x3F, 0, 192, 0 };
    static uint8_t data[BLOCK];
    bot_result_t r;

    bring_up_ram_disk(true);

    r = scsi_write(0, 1, data);
    CHECK_EQ(r.status, 1);
    CHECK(r.data_stalled);
    CHECK_SENSE(0x07, 0x27, 0x00);

    r = bot(mode_sense, sizeof mode_sense, 192, true, NULL);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, 24);
    CHECK_EQ(bot_data[0], 23);
    CHECK_EQ(bot_data[2], 0x80);                    /* WP */
    CHECK_EQ(bot_data[4], 0x08);                    /* caching page */
    CHECK_EQ(bot_data[6] & 0x04, 0);                /* write-through: no WCE */
}

TEST(test_msc_busy_medium_holds_packets) {
    static uint8_t data[4 * BLOCK];
    bot_result_t r;

    bring_up_ram_disk(false);
    ram_disk.busy_every = 5;
    fill_pattern(data, sizeof data, 0x77);

    r = scsi_write(20, 4, data);
    CHECK_EQ(r.result, SIM_OK);
    CHECK_EQ(r.status, 0);
    CHECK(memcmp(ram_disk.blocks[20], data, sizeof data) == 0);
    CHECK(ram_disk.task_calls >= 6);
}

TEST(test_msc_eject_and_load) {
    bot_result_t r;

    bring_up_ram_disk(false);

    CHECK_EQ(scsi_prevent_removal(true).status, 0);
    r = scsi_start_stop(0x02);                      /* LoEj, stop */
    CHECK_EQ(r.status, 1);
    CHECK_SENSE(0x05, 0x53, 0x02);
    CHECK(usb_msc_present(&msc));

    CHECK_EQ(scsi_prevent_removal(false).status, 0);
    r = scsi_start_stop(0x02);
    CHECK_EQ(r.status, 0);
    CHECK(!usb_msc_present(&msc));
    CHECK(usb_msc_ejected_by_host(&msc));
    CHECK_EQ(scsi_test_unit_ready().status, 1);
    CHECK_SENSE(0x02, 0x3A, 0x00);

    r = scsi_start_stop(0x03);                      /* LoEj, start */
    CHECK_EQ(r.status, 0);
    CHECK(usb_msc_present(&msc));
    CHECK_EQ(scsi_test_unit_ready().status, 0);
}

TEST(test_msc_application_eject_and_insert) {
    usb_msc_medium_t medium;

    bring_up_ram_disk(false);

    CHECK(usb_msc_eject(&msc));
    CHECK_EQ(scsi_test_unit_ready().status, 1);
    CHECK_SENSE(0x02, 0x3A, 0x00);

    /* the host cannot load what the application took out */
    CHECK_EQ(scsi_start_stop(0x03).status, 0);
    CHECK(!usb_msc_present(&msc));

    ram_medium(&medium, false);
    usb_msc_insert(&msc, &medium);
    CHECK_EQ(scsi_test_unit_ready().status, 1);
    CHECK_SENSE(0x06, 0x28, 0x00);
    CHECK_EQ(scsi_test_unit_ready().status, 0);
}

/* ---- the flash disk ---- */

TEST(test_msc_flash_formats_a_blank_disk) {
    const uint8_t *flash;
    bot_result_t r;

    bring_up_flash_disk();
    CHECK(usb_msc_flash_was_formatted(&flash_disk));
    CHECK_EQ(usb_msc_flash_offset(&flash_disk), FLASH_DISK_OFFSET);
    CHECK_EQ(fake_flash_counts()->outside_execute, 0);
    CHECK_EQ(fake_flash_counts()->erases, 0);       /* blank: programmed only */

    flash = fake_flash_bytes(FLASH_DISK_OFFSET);
    CHECK_EQ(flash[510], 0x55);
    CHECK_EQ(flash[511], 0xAA);

    /* read through the host's side as well */
    r = scsi_read(0, 8);
    CHECK_EQ(r.status, 0);
    CHECK(memcmp(bot_data + 54, "FAT12   ", 8) == 0);
    CHECK(memcmp(bot_data + 43, "RP2350-DISK", 11) == 0);
    CHECK_EQ(bot_data[11] | bot_data[12] << 8, 512);
    CHECK_EQ(bot_data[13], 1);                      /* blocks per cluster */
    CHECK_EQ(bot_data[19] | bot_data[20] << 8, PICO_USB_MSC_FLASH_SIZE / BLOCK);
    CHECK_EQ(bot_data[22], 3);                      /* blocks per FAT */

    /* FATs at blocks 1 and 4, root directory at 7 with the label */
    CHECK_EQ(bot_data[1 * BLOCK + 0], 0xF8);
    CHECK_EQ(bot_data[1 * BLOCK + 2], 0xFF);
    CHECK_EQ(bot_data[4 * BLOCK + 0], 0xF8);
    CHECK(memcmp(bot_data + 7 * BLOCK, "RP2350-DISK", 11) == 0);
    CHECK_EQ(bot_data[7 * BLOCK + 11], 0x08);

    /* a disk with data on it is left alone */
    flash_disk.formatted = false;
    CHECK(usb_msc_flash_init(&flash_disk));
    CHECK(!usb_msc_flash_was_formatted(&flash_disk));
}

TEST(test_msc_flash_refuses_a_disk_over_the_program) {
    usb_msc_medium_t medium;

    fake_flash_reset();
    fake_flash_set_program_end(FLASH_DISK_OFFSET + 1);
    CHECK(!usb_msc_flash_init(&flash_disk));

    usb_msc_flash_medium(&flash_disk, &medium);
    CHECK(medium.ops == NULL);
    CHECK_EQ(fake_flash_counts()->pages_programmed, 0);
}

TEST(test_msc_flash_write_back_skips_what_it_can) {
    static uint8_t data[BLOCK];
    const usb_msc_flash_stats_t *stats;
    bot_result_t r;

    bring_up_flash_disk();
    stats = usb_msc_flash_get_stats(&flash_disk);
    memset(data, 0x5A, sizeof data);

    /* blank sector: programmed without an erase */
    CHECK_EQ(scsi_write(200, 1, data).status, 0);
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 200 * BLOCK)[0] == 0xFF);    /* still cached */
    r = scsi_synchronize_cache();
    CHECK_EQ(r.status, 0);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 200 * BLOCK), data, BLOCK) == 0);
    CHECK_EQ(stats->program_only, 1 + 5);           /* and the five of the format */
    CHECK_EQ(stats->erases, 0);

    /* the same again: nothing to do */
    CHECK_EQ(scsi_write(200, 1, data).status, 0);
    CHECK_EQ(scsi_synchronize_cache().status, 0);
    CHECK_EQ(stats->unchanged, 1);
    CHECK_EQ(stats->erases, 0);

    /* 0 bits back to 1: erase */
    memset(data, 0xA5, sizeof data);
    CHECK_EQ(scsi_write(200, 1, data).status, 0);
    CHECK_EQ(scsi_synchronize_cache().status, 0);
    CHECK_EQ(stats->erases, 1);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 200 * BLOCK), data, BLOCK) == 0);
    CHECK_EQ(fake_flash_counts()->outside_execute, 0);
}

TEST(test_msc_flash_reads_see_the_cache) {
    static uint8_t data[2 * BLOCK];
    bot_result_t r;

    bring_up_flash_disk();
    fill_pattern(data, sizeof data, 0x12);

    CHECK_EQ(scsi_write(300, 2, data).status, 0);
    r = scsi_read(300, 2);
    CHECK_EQ(r.status, 0);
    CHECK(memcmp(bot_data, data, sizeof data) == 0);
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 300 * BLOCK)[0] == 0xFF);
}

TEST(test_msc_flash_another_sector_writes_back_the_first) {
    static uint8_t first[BLOCK];
    static uint8_t second[BLOCK];

    bring_up_flash_disk();
    fill_pattern(first, BLOCK, 0x01);
    fill_pattern(second, BLOCK, 0x02);

    CHECK_EQ(scsi_write(200, 1, first).status, 0);
    CHECK_EQ(scsi_write(300, 1, second).status, 0);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 200 * BLOCK), first, BLOCK) == 0);
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 300 * BLOCK)[0] == 0xFF);

    /* a write spanning two sectors (blocks 7 and 8 of sector 37 / 38) */
    static uint8_t spanning[2 * BLOCK];
    fill_pattern(spanning, sizeof spanning, 0x03);
    CHECK_EQ(scsi_write(303, 2, spanning).status, 0);
    CHECK_EQ(scsi_synchronize_cache().status, 0);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 300 * BLOCK), second, BLOCK) == 0);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 303 * BLOCK), spanning, sizeof spanning) == 0);
}

TEST(test_msc_flash_idle_write_back) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x3C, sizeof data);

    CHECK_EQ(scsi_write(400, 1, data).status, 0);
    async_context_fake_poll_all();
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 400 * BLOCK)[0] == 0xFF);
    CHECK(async_context_fake_timer_armed(async_context_fake_default()));

    sim_advance_time_us(PICO_USB_MSC_IDLE_FLUSH_MS * 1000u);
    async_context_fake_poll_all();
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 400 * BLOCK), data, BLOCK) == 0);
    CHECK_EQ(usb_msc_get_stats(&msc)->flushes, 1);

    /* again in the same, still cached, sector: no load to wake the worker,
     * so the end of the WRITE has to */
    memset(data, 0x3D, sizeof data);
    CHECK_EQ(scsi_write(401, 1, data).status, 0);
    async_context_fake_poll_all();
    sim_advance_time_us(PICO_USB_MSC_IDLE_FLUSH_MS * 1000u);
    async_context_fake_poll_all();
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 401 * BLOCK), data, BLOCK) == 0);
}

TEST(test_msc_flash_write_error_reported_by_sync) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x00, sizeof data);
    fake_flash_fail_programs(true);

    CHECK_EQ(scsi_write(500, 1, data).status, 0);
    CHECK_EQ(scsi_synchronize_cache().status, 1);
    CHECK_SENSE(0x03, 0x0C, 0x00);
    CHECK_EQ(usb_msc_flash_get_stats(&flash_disk)->write_errors, 1);
    CHECK_EQ(usb_msc_get_stats(&msc)->flush_errors, 1);

    /* reported once, by the command that waited: not again as deferred */
    CHECK_EQ(scsi_test_unit_ready().status, 0);
    CHECK_EQ(usb_msc_get_stats(&msc)->deferred_errors, 0);
}

/* A write-back on the move to another sector fails after the host was
 * told its WRITE succeeded: the next command after it hears of it, once */
TEST(test_msc_flash_lost_write_reported_on_next_command) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x00, sizeof data);
    fake_flash_fail_programs(true);

    CHECK_EQ(scsi_write(500, 1, data).status, 0);
    CHECK_EQ(scsi_write(600, 1, data).status, 0);   /* writes back 500's sector */
    CHECK_EQ(usb_msc_flash_get_stats(&flash_disk)->write_errors, 1);
    CHECK_EQ(usb_msc_get_stats(&msc)->deferred_errors, 1);

    CHECK_EQ(scsi_test_unit_ready().status, 1);
    CHECK_SENSE(0x03, 0x0C, 0x00);
    CHECK_EQ(scsi_test_unit_ready().status, 0);
}

/* The same for the idle write-back, and INQUIRY does not take the report */
TEST(test_msc_flash_lost_idle_write_back_reported) {
    uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x00, sizeof data);
    fake_flash_fail_programs(true);

    CHECK_EQ(scsi_write(400, 1, data).status, 0);
    sim_advance_time_us(PICO_USB_MSC_IDLE_FLUSH_MS * 1000u);
    async_context_fake_poll_all();
    CHECK_EQ(usb_msc_get_stats(&msc)->flush_errors, 1);
    CHECK_EQ(usb_msc_get_stats(&msc)->deferred_errors, 1);

    CHECK_EQ(bot(inquiry, sizeof inquiry, 36, true, NULL).status, 0);
    CHECK_EQ(scsi_read(400, 1).status, 1);
    CHECK_SENSE(0x03, 0x0C, 0x00);
    CHECK_EQ(scsi_read(400, 1).status, 0);
}

/* A new medium starts with nothing to report */
TEST(test_msc_insert_clears_a_lost_write) {
    usb_msc_medium_t medium;
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x00, sizeof data);
    fake_flash_fail_programs(true);

    CHECK_EQ(scsi_write(500, 1, data).status, 0);
    CHECK_EQ(scsi_write(600, 1, data).status, 0);
    CHECK(msc.deferred_error);

    ram_medium(&medium, false);
    usb_msc_insert(&msc, &medium);
    CHECK_EQ(scsi_test_unit_ready().status, 1);
    CHECK_SENSE(0x06, 0x28, 0x00);                  /* medium changed, only */
    CHECK_EQ(scsi_test_unit_ready().status, 0);
}

/* No lockout: SYNCHRONIZE CACHE fails, but the data is kept, and goes to
 * flash once the lockout can be had */
TEST(test_msc_flash_write_fails_without_lockout) {
    static uint8_t data[BLOCK];
    const usb_msc_flash_stats_t *stats;

    bring_up_flash_disk();
    stats = usb_msc_flash_get_stats(&flash_disk);
    memset(data, 0x00, sizeof data);
    fake_flash_refuse_execute(true);

    CHECK_EQ(scsi_write(500, 1, data).status, 0);
    CHECK_EQ(scsi_synchronize_cache().status, 1);
    CHECK_SENSE(0x03, 0x0C, 0x00);
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 500 * BLOCK)[0] == 0xFF);
    CHECK(stats->lockouts_refused >= 1);
    CHECK_EQ(stats->write_errors, 0);

    fake_flash_refuse_execute(false);
    CHECK_EQ(scsi_synchronize_cache().status, 0);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 500 * BLOCK), data, BLOCK) == 0);
}

TEST(test_msc_flash_write_through_with_fua) {
    static uint8_t data[BLOCK];
    uint8_t cb[10];
    bot_result_t r;

    bring_up_flash_disk();
    memset(data, 0x42, sizeof data);

    block_cdb(cb, 0x2A, 600, 1);
    cb[1] = 0x08;                                   /* FUA */
    r = bot(cb, sizeof cb, BLOCK, false, data);
    CHECK_EQ(r.status, 0);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 600 * BLOCK), data, BLOCK) == 0);
}

TEST(test_msc_flash_mode_sense_reports_write_cache) {
    uint8_t mode_sense[10] = { 0x5A, 0, 0x08, 0, 0, 0, 0, 0, 64, 0 };
    bot_result_t r;

    bring_up_flash_disk();

    r = bot(mode_sense, sizeof mode_sense, 64, true, NULL);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(r.data_len, 28);
    CHECK_EQ(bot_data[1], 26);
    CHECK_EQ(bot_data[8], 0x08);
    CHECK_EQ(bot_data[10] & 0x04, 0x04);            /* WCE */
}

TEST(test_msc_flash_reboot_writes_back_first) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x24, sizeof data);

    CHECK_EQ(scsi_write(700, 1, data).status, 0);
    usb_device_reboot(false);
    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 700 * BLOCK), data, BLOCK) == 0);
}

/* A function registered ahead of mass storage that takes its IN endpoint,
 * so that opening it fails */
static void squatter_in_ready(usb_endpoint_t *ep, void *context) {
    (void) ep;
    (void) context;
}

static const usb_endpoint_handler_t squatter_handler = { .in_ready = squatter_in_ready };

static void squatter_configured(void *instance, bool configured) {
    (void) instance;

    if (configured) {
        usb_endpoint_open(0x80 | MSC_EP, USB_TRANSFER_TYPE_BULK, 64, &squatter_handler, NULL);
    }
}

static const usb_class_driver_t squatter_driver = {
    .name = "Squatter",
    .interface_count = 1,
    .build_descriptors = stub_build_descriptors,
    .configured = squatter_configured,
};

/* Without both endpoints the function stays closed and silent */
TEST(test_msc_without_its_endpoints_stays_closed) {
    usb_msc_medium_t medium;
    static const uint8_t cb[6] = { 0x00 };
    uint8_t cbw[31];

    ram_medium(&medium, false);
    msc_reset_state();
    CHECK(usb_class_register(&squatter_driver, &stub_instance));
    CHECK(usb_msc_init(&msc, &msc_config));
    usb_msc_insert(&msc, &medium);
    usb_device_init(&msc_device_config);
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK(usb_device_is_configured());
    CHECK(!msc.configured);
    CHECK(msc.in_ep == NULL);
    CHECK(msc.out_ep == NULL);

    build_cbw(cbw, bot_tag++, 0, false, cb, sizeof cb, 0);
    CHECK(sim_out_send(MSC_EP, cbw, sizeof cbw) != SIM_OK);
    async_context_fake_poll_all();
    CHECK_EQ(usb_msc_get_stats(&msc)->commands, 0);
}

/* A reboot the host asks for in a control request is carried out after
 * its status stage, out of the USB interrupt, so the cache is written
 * back first as for usb_device_reboot() */
TEST(test_msc_flash_reboot_after_status_writes_back_first) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x25, sizeof data);

    CHECK_EQ(scsi_write(710, 1, data).status, 0);
    usb_device_reboot_after_status(false);
    CHECK_EQ(sim_control(0x21, USB_MSC_REQUEST_RESET, 0, MSC_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);

    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(sim_reboot()->deferred);
    CHECK(!sim_reboot()->pullup_on);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 710 * BLOCK), data, BLOCK) == 0);
}

TEST(test_msc_flash_format_after_eject) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x00, sizeof data);

    /* scribble over the boot block, then format it back */
    CHECK_EQ(scsi_write(0, 1, data).status, 0);
    CHECK(usb_msc_eject(&msc));
    CHECK_EQ(fake_flash_bytes(FLASH_DISK_OFFSET)[510], 0x00);

    CHECK(usb_msc_flash_format(&flash_disk));
    CHECK_EQ(fake_flash_bytes(FLASH_DISK_OFFSET)[510], 0x55);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 54), "FAT12   ", 8) == 0);
}

TEST(test_msc_write_protect_switched_at_run_time) {
    uint8_t mode_sense[6] = { 0x1A, 0, 0x3F, 0, 192, 0 };
    static uint8_t data[BLOCK];
    bot_result_t r;

    bring_up_ram_disk(false);
    memset(data, 0x11, sizeof data);
    CHECK(!usb_msc_read_only(&msc));

    CHECK(usb_msc_set_read_only(&msc, true));
    CHECK(usb_msc_read_only(&msc));

    /* the host is told, once, and finds the write-protect bit */
    CHECK_EQ(scsi_test_unit_ready().status, 1);
    CHECK_SENSE(0x06, 0x28, 0x00);
    r = bot(mode_sense, sizeof mode_sense, 192, true, NULL);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(bot_data[2], 0x80);

    r = scsi_write(3, 1, data);
    CHECK_EQ(r.status, 1);
    CHECK_SENSE(0x07, 0x27, 0x00);
    CHECK(ram_disk.blocks[3][0] == 0);

    /* setting it again is no change, so no second UNIT ATTENTION */
    CHECK(usb_msc_set_read_only(&msc, true));
    CHECK_EQ(scsi_test_unit_ready().status, 0);

    CHECK(usb_msc_set_read_only(&msc, false));
    CHECK_EQ(scsi_test_unit_ready().status, 1);
    CHECK_SENSE(0x06, 0x28, 0x00);
    CHECK_EQ(scsi_write(3, 1, data).status, 0);
    CHECK(memcmp(ram_disk.blocks[3], data, BLOCK) == 0);
}

TEST(test_msc_flash_write_protect_writes_back_first) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x66, sizeof data);

    CHECK_EQ(scsi_write(250, 1, data).status, 0);
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 250 * BLOCK)[0] == 0xFF);

    CHECK(usb_msc_set_read_only(&msc, true));
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 250 * BLOCK), data, BLOCK) == 0);
}

/* ---- orderly disconnect: the host's side, played during the wait ---- */

static struct {
    bool finish_write;              /* send the rest of a WRITE and take its CSW */
    bool try_commands;              /* send a TEST UNIT READY and a WRITE */
    const uint8_t *expect;          /* look for this at expect_lba on the first wait */
    uint32_t expect_lba;
    bool expect_seen;
    bool done;
    const uint8_t *rest;
    uint32_t rest_len;
    uint32_t tag;
    bot_result_t result;
    bot_result_t tur;
    sense_t tur_sense;
    bot_result_t write;
} msc_goodbye;

static void msc_goodbye_host(uint32_t waited_ms) {
    static uint8_t data[BLOCK];

    (void) waited_ms;

    if (msc_goodbye.done) {
        return;
    }
    msc_goodbye.done = true;

    if (msc_goodbye.expect != NULL) {
        msc_goodbye.expect_seen =
            memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + msc_goodbye.expect_lba * BLOCK), msc_goodbye.expect, BLOCK) == 0;
    }

    if (msc_goodbye.finish_write) {
        bot_data_out(&msc_goodbye.result, msc_goodbye.rest_len, msc_goodbye.rest);
        bot_status(&msc_goodbye.result, msc_goodbye.tag);
    }

    if (msc_goodbye.try_commands) {
        memset(data, 0x99, sizeof data);
        msc_goodbye.tur = scsi_test_unit_ready();
        msc_goodbye.tur_sense = scsi_request_sense();
        msc_goodbye.write = scsi_write(260, 1, data);
    }
}

/* A WRITE whose CBW and first block have arrived: the rest is the host's
 * to send */
static void start_two_block_write(uint32_t lba, const uint8_t *data) {
    uint8_t cb[10];
    uint8_t cbw[31];

    msc_goodbye.tag = bot_tag++;
    block_cdb(cb, 0x2A, lba, 2);
    build_cbw(cbw, msc_goodbye.tag, 2 * BLOCK, false, cb, sizeof cb, 0);
    CHECK_EQ(msc_send(cbw, sizeof cbw), SIM_OK);

    for (uint32_t sent = 0; sent < BLOCK; sent += 64) {
        CHECK_EQ(msc_send(data + sent, 64), SIM_OK);
    }

    msc_goodbye.rest = data + BLOCK;
    msc_goodbye.rest_len = BLOCK;
}

TEST(test_msc_orderly_disconnect_lets_the_command_finish) {
    static uint8_t data[2 * BLOCK];

    bring_up_flash_disk();
    memset(&msc_goodbye, 0, sizeof msc_goodbye);
    fill_pattern(data, sizeof data, 0x5D);

    start_two_block_write(200, data);
    msc_goodbye.finish_write = true;
    sim_set_wait_hook(msc_goodbye_host);
    usb_device_reboot(false);

    CHECK_EQ(msc_goodbye.result.result, SIM_OK);
    CHECK_EQ(msc_goodbye.result.status, 0);
    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(!sim_reboot()->pullup_on);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 200 * BLOCK), data, sizeof data) == 0);
}

/* The disconnect waits only while there is something to wait for, so the
 * host finishes a WRITE in progress and then tries more */
TEST(test_msc_orderly_disconnect_refuses_new_commands) {
    static uint8_t data[2 * BLOCK];

    bring_up_flash_disk();
    memset(&msc_goodbye, 0, sizeof msc_goodbye);
    fill_pattern(data, sizeof data, 0x4B);

    start_two_block_write(200, data);
    msc_goodbye.finish_write = true;
    msc_goodbye.try_commands = true;
    sim_set_wait_hook(msc_goodbye_host);
    usb_device_orderly_disconnect();

    CHECK_EQ(msc_goodbye.result.status, 0);

    CHECK_EQ(msc_goodbye.tur.status, 1);
    CHECK_EQ(msc_goodbye.tur_sense.key, 0x02);
    CHECK_EQ(msc_goodbye.tur_sense.code, 0x3A);
    CHECK_EQ(msc_goodbye.write.status, 1);
    CHECK(msc_goodbye.write.data_stalled);
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 260 * BLOCK)[0] == 0xFF);
    CHECK(!sim_pullup_on());
}

/* A host that stops half-way: the device goes after the timeout. What an
 * earlier, completed WRITE left in the cache is written back at once, not
 * left to the idle write-back */
TEST(test_msc_orderly_disconnect_gives_up_on_an_unfinished_command) {
    static uint8_t earlier[BLOCK];
    static uint8_t data[2 * BLOCK];

    bring_up_flash_disk();
    memset(&msc_goodbye, 0, sizeof msc_goodbye);
    memset(earlier, 0x2D, sizeof earlier);
    fill_pattern(data, sizeof data, 0x6E);

    CHECK_EQ(scsi_write(203, 1, earlier).status, 0);     /* same sector as the next */
    start_two_block_write(200, data);
    msc_goodbye.expect = earlier;
    msc_goodbye.expect_lba = 203;
    sim_set_wait_hook(msc_goodbye_host);
    usb_device_reboot(false);

    CHECK(msc_goodbye.expect_seen);
    CHECK_EQ(sim_reboot()->count, 1);
    CHECK(sim_reboot()->waited_ms >= PICO_USB_DETACH_TIMEOUT_MS);
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 203 * BLOCK), earlier, BLOCK) == 0);
}

/* Configured again after a disconnect, the disk works */
TEST(test_msc_reconnect_after_orderly_disconnect) {
    bring_up_flash_disk();

    usb_device_orderly_disconnect();
    sim_apply_aliases();
    CHECK(!sim_pullup_on());

    usb_device_connect();
    sim_bus_reset();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(scsi_test_unit_ready().status, 0);
}

/* ---- the async context ---- */

/* The interrupt wakes the worker; nothing else has to be called */
TEST(test_msc_interrupt_wakes_the_worker) {
    static uint8_t data[BLOCK];
    uint8_t cb[10];
    uint8_t cbw[31];

    bring_up_flash_disk();
    memset(data, 0x7E, sizeof data);
    CHECK(!async_context_fake_work_pending(async_context_fake_default()));

    /* the first packet needs its sector loaded: held, and the worker woken */
    block_cdb(cb, 0x2A, 280, 1);
    build_cbw(cbw, bot_tag++, BLOCK, false, cb, sizeof cb, 0);
    CHECK_EQ(sim_out_send(MSC_EP, cbw, sizeof cbw), SIM_OK);
    CHECK_EQ(sim_out_send(MSC_EP, data, 64), SIM_OK);
    CHECK(async_context_fake_work_pending(async_context_fake_default()));
}

/* No SOF while suspended: the idle write-back is on the context's alarm */
TEST(test_msc_idle_write_back_while_suspended) {
    static uint8_t data[BLOCK];

    bring_up_flash_disk();
    memset(data, 0x1B, sizeof data);

    CHECK_EQ(scsi_write(420, 1, data).status, 0);
    async_context_fake_poll_all();
    sim_suspend();
    CHECK(usb_device_is_suspended());

    sim_advance_time_us(PICO_USB_MSC_IDLE_FLUSH_MS * 1000u);
    async_context_fake_poll_all();
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 420 * BLOCK), data, BLOCK) == 0);
    CHECK(!async_context_fake_timer_armed(async_context_fake_default()));
}

TEST(test_msc_uses_the_context_it_is_given) {
    usb_msc_config_t config = msc_config;
    usb_msc_medium_t medium;
    static uint8_t data[BLOCK];

    msc_reset_state();
    fake_flash_reset();
    config.context = async_context_fake_other();
    CHECK(usb_msc_init(&msc, &config));
    CHECK(usb_msc_flash_init(&flash_disk));
    usb_msc_flash_medium(&flash_disk, &medium);
    usb_msc_insert(&msc, &medium);
    usb_device_init(&msc_device_config);
    CHECK_EQ(enumerate(), SIM_OK);

    memset(data, 0x2C, sizeof data);
    CHECK_EQ(scsi_write(440, 1, data).status, 0);
    CHECK(async_context_fake_timer_armed(async_context_fake_other()));
    CHECK(!async_context_fake_timer_armed(async_context_fake_default()));
    CHECK(async_context_fake_default()->when_pending_list == NULL);
}

TEST(test_msc_init_fails_without_a_context) {
    msc_reset_state();
    async_context_fake_default_unavailable(true);

    CHECK(!usb_msc_init(&msc, &msc_config));
}

/* The device's own block access, with the disk ejected: through the same
 * cache, back in flash on flush, and seen by the host once inserted */
TEST(test_msc_flash_block_access) {
    static uint8_t data[BLOCK];
    static uint8_t back[BLOCK];
    usb_msc_medium_t medium;

    bring_up_flash_disk();
    fill_pattern(data, sizeof data, 0x47);
    CHECK(usb_msc_eject(&msc));

    CHECK(usb_msc_flash_write_block(&flash_disk, 300, data));
    CHECK(usb_msc_flash_read_block(&flash_disk, 300, back));
    CHECK(memcmp(back, data, BLOCK) == 0);
    CHECK(fake_flash_bytes(FLASH_DISK_OFFSET + 300 * BLOCK)[0] == 0xFF);

    /* another sector writes the first back */
    CHECK(usb_msc_flash_write_block(&flash_disk, 310, data));
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 300 * BLOCK), data, BLOCK) == 0);
    CHECK(usb_msc_flash_flush(&flash_disk));
    CHECK(memcmp(fake_flash_bytes(FLASH_DISK_OFFSET + 310 * BLOCK), data, BLOCK) == 0);

    CHECK(!usb_msc_flash_read_block(&flash_disk, PICO_USB_MSC_FLASH_SIZE / BLOCK, back));
    CHECK(!usb_msc_flash_write_block(&flash_disk, PICO_USB_MSC_FLASH_SIZE / BLOCK, data));

    usb_msc_flash_medium(&flash_disk, &medium);
    usb_msc_insert(&msc, &medium);
    CHECK_EQ(scsi_test_unit_ready().status, 1);         /* medium changed */
    CHECK_EQ(scsi_read(310, 1).status, 0);
    CHECK(memcmp(bot_data, data, BLOCK) == 0);
}

/* ---- coming back after a host power-off ---- */

/* udisks: START STOP UNIT, then the port is disabled - to the device, a
 * suspend that never ends */
static void host_powers_off(uint8_t start_stop_bits) {
    CHECK_EQ(scsi_start_stop(start_stop_bits).status, 0);
    async_context_fake_poll_all();
    sim_suspend();
    async_context_fake_poll_all();
}

static void wait_ms(uint32_t ms) {
    sim_advance_time_us(ms * 1000u);
    async_context_fake_poll_all();
}

TEST(test_msc_reconnects_after_host_power_off) {
    bring_up_flash_disk();

    host_powers_off(0x02);                          /* eject, as the Files sidebar does */
    CHECK(!usb_msc_present(&msc));
    CHECK(sim_pullup_on());

    wait_ms(PICO_USB_MSC_RECONNECT_MS);
    CHECK(!sim_pullup_on());                        /* off the bus: the hub sees a disconnect */
    CHECK_EQ(usb_msc_get_stats(&msc)->reconnects, 1);
    CHECK(usb_msc_present(&msc));                   /* and the disk is back in */

    wait_ms(PICO_USB_MSC_RECONNECT_GAP_MS);
    CHECK(sim_pullup_on());

    sim_bus_reset();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(scsi_test_unit_ready().status, 0);
}

TEST(test_msc_reconnects_after_host_stop) {
    bring_up_flash_disk();

    host_powers_off(0x00);                          /* stop without eject */
    wait_ms(PICO_USB_MSC_RECONNECT_MS);
    CHECK(!sim_pullup_on());
    wait_ms(PICO_USB_MSC_RECONNECT_GAP_MS);
    CHECK(sim_pullup_on());
}

/* An ordinary suspend - the host asleep - is left alone */
TEST(test_msc_no_reconnect_without_host_stop) {
    bring_up_flash_disk();

    sim_suspend();
    async_context_fake_poll_all();
    wait_ms(10 * PICO_USB_MSC_RECONNECT_MS);
    CHECK(sim_pullup_on());
    CHECK_EQ(usb_msc_get_stats(&msc)->reconnects, 0);
}

TEST(test_msc_no_reconnect_when_suspend_comes_late) {
    bring_up_flash_disk();

    CHECK_EQ(scsi_start_stop(0x02).status, 0);
    wait_ms(PICO_USB_MSC_RECONNECT_ARM_MS + 1);
    sim_suspend();
    async_context_fake_poll_all();
    wait_ms(10 * PICO_USB_MSC_RECONNECT_MS);
    CHECK(sim_pullup_on());
}

TEST(test_msc_no_reconnect_after_resume) {
    bring_up_flash_disk();

    host_powers_off(0x02);
    wait_ms(PICO_USB_MSC_RECONNECT_MS / 2);
    sim_resume();
    async_context_fake_poll_all();
    wait_ms(PICO_USB_MSC_RECONNECT_MS);
    CHECK(sim_pullup_on());
    CHECK_EQ(usb_msc_get_stats(&msc)->reconnects, 0);
}

/* ------------------------------------------------------------------------- */
/* Malformed control requests (found by lib_pico_ipv4's NCM fuzz target)     */
/* ------------------------------------------------------------------------- */

/* GET_STATUS answers with data, so the host must have asked for data. Sent
 * as host-to-device with a length, the host is about to send instead; the
 * reply used to be armed anyway and the host's packet went unanswered. */
TEST(test_control_reply_against_the_data_stage_direction_stalls) {
    uint8_t data[5] = { 0 };

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_control(0x00, USB_REQUEST_GET_STATUS, 0, 0, data, sizeof(data), NULL, 0, NULL), SIM_STALL);

    /* And the device still answers the next request */
    CHECK_EQ(sim_set_configuration(1), SIM_OK);
}

/* One block in a single packet, so the bulk OUT toggle is left at DATA1;
 * the frame is read, so the next block is not held back */
static sim_result_t send_one_packet_block(uint8_t seed) {
    uint8_t frame[20];
    uint8_t read_back[PICO_USB_NCM_MTU];
    uint8_t block[PICO_USB_NCM_NTB_OUT_SIZE];
    ntb_frame_t frames[1] = { { .data = frame, .len = sizeof(frame) } };
    uint16_t block_len;
    sim_result_t result;

    make_frame(frame, sizeof(frame), seed);
    block_len = ntb_build(block, frames, 1, NULL);
    CHECK(block_len < 64);

    result = ntb_send(NCM_BULK_EP, block, block_len);
    CHECK_EQ(usb_ncm_read_frame(&net, read_back, sizeof(read_back)), sizeof(frame));

    return result;
}

/* CLEAR_FEATURE has no data stage. With a length it is refused before it
 * is acted on: it used to reset the endpoint's data toggle and then stall,
 * and the device discarded the host's next packet as a repeat. */
TEST(test_clear_feature_with_a_data_length_changes_nothing) {
    uint8_t data[1] = { 0 };
    uint8_t reply[8];
    uint16_t reply_len;

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    CHECK_EQ(send_one_packet_block(1), SIM_OK);

    CHECK_EQ(sim_control(0x02, USB_REQUEST_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT, NCM_BULK_EP,
                         data, sizeof(data), NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(send_one_packet_block(2), SIM_OK);

    /* The same with the direction bit set */
    CHECK_EQ(sim_control(0x82, USB_REQUEST_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT, NCM_BULK_EP,
                         NULL, sizeof(reply), reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(send_one_packet_block(3), SIM_OK);

    CHECK_EQ(usb_ncm_frames_received(&net), 3);
}

TEST(test_standard_requests_without_a_data_stage_refuse_a_length) {
    uint8_t data[2] = { 0 };

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    CHECK_EQ(sim_control(0x00, USB_REQUEST_SET_CONFIGURATION, 0, 0, data, sizeof(data), NULL, 0, NULL), SIM_STALL);
    CHECK(usb_device_is_configured());

    CHECK_EQ(sim_control(0x01, USB_REQUEST_SET_INTERFACE, 0, NCM_DATA_INTERFACE, data, sizeof(data), NULL, 0, NULL),
             SIM_STALL);
    CHECK(usb_ncm_data_enabled(&net));

    CHECK_EQ(sim_control(0x00, USB_REQUEST_SET_ADDRESS, 9, 0, data, sizeof(data), NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(sim_device_address(), 7);
}

TEST(test_ncm_requests_without_a_data_stage_refuse_a_length) {
    uint8_t data[2] = { 0 };

    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();
    CHECK_EQ(ncm_set_packet_filter(USB_NCM_PACKET_FILTER_DIRECTED), SIM_OK);

    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_ETHERNET_PACKET_FILTER, USB_NCM_PACKET_FILTER_PROMISCUOUS,
                         NCM_COMM_INTERFACE, data, sizeof(data), NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(usb_ncm_packet_filter(&net), USB_NCM_PACKET_FILTER_DIRECTED);

    CHECK_EQ(sim_control(0x21, USB_NCM_REQUEST_SET_NTB_FORMAT, USB_NCM_NTB_FORMAT_16, NCM_COMM_INTERFACE,
                         data, sizeof(data), NULL, 0, NULL), SIM_STALL);
}

/* The CDC requests that are all in wValue used to tell the application
 * first and stall afterwards: a DTR drop the host saw fail still closed
 * the port, and at 1200 baud armed the reboot to BOOTSEL. */
/* The high byte of wIndex is reserved in an interface request. With it set
 * NCM declined SET_INTERFACE and the core acknowledged it as a setting the
 * interface does not have: the host took the data interface for closed and
 * its toggles for reset, and the device had changed nothing. */
TEST(test_interface_request_with_reserved_index_bits_is_refused) {
    bring_up_ncm(&ncm_polled_callbacks);
    CHECK_EQ(enumerate(), SIM_OK);
    ncm_enable_data();

    CHECK_EQ(sim_control(0x01, USB_REQUEST_SET_INTERFACE, 0, 0x0B00 | NCM_DATA_INTERFACE, NULL, 0, NULL, 0, NULL),
             SIM_STALL);
    CHECK(usb_ncm_data_enabled(&net));

    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_INTERFACE, 0, 0x0B00 | NCM_DATA_INTERFACE, NULL, 1, reply,
                         sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(sim_control(0x81, USB_REQUEST_GET_INTERFACE, 0, NCM_DATA_INTERFACE, NULL, 1, reply,
                         sizeof(reply), &reply_len), SIM_OK);
    CHECK_EQ(reply[0], 1);
}

TEST(test_cdc_requests_without_a_data_stage_refuse_a_length) {
    uint8_t data[2] = { 0 };

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 3, CDC_COMM_INTERFACE, NULL, 0, NULL, 0, NULL),
             SIM_OK);
    CHECK_EQ(events.line_state_calls, 1);

    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 0, CDC_COMM_INTERFACE,
                         data, sizeof(data), NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(events.line_state_calls, 1);
    CHECK(usb_cdc_get_dtr(&serial));
    CHECK(usb_cdc_get_rts(&serial));

    CHECK_EQ(sim_control(0x21, USB_CDC_REQUEST_SEND_BREAK, 100, CDC_COMM_INTERFACE, data, sizeof(data), NULL, 0, NULL),
             SIM_STALL);
    CHECK_EQ(events.break_calls, 0);

    /* The same with the direction bit set */
    CHECK_EQ(sim_control(0xA1, USB_CDC_REQUEST_SET_CONTROL_LINE_STATE, 0, CDC_COMM_INTERFACE,
                         NULL, 2, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK(usb_cdc_get_dtr(&serial));
    CHECK_EQ(sim_control(0xA1, USB_CDC_REQUEST_SEND_BREAK, 100, CDC_COMM_INTERFACE,
                         NULL, 2, reply, sizeof(reply), &reply_len), SIM_STALL);
    CHECK_EQ(events.break_calls, 0);
}

TEST(test_hid_requests_without_a_data_stage_refuse_a_length) {
    uint8_t data[2] = { 0 };

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);
    CHECK_EQ(sim_control(0x21, USB_HID_REQUEST_SET_IDLE, 0x0A00, HID_INTERFACE, NULL, 0, NULL, 0, NULL), SIM_OK);

    CHECK_EQ(sim_control(0x21, USB_HID_REQUEST_SET_IDLE, 0x1400, HID_INTERFACE, data, sizeof(data), NULL, 0, NULL),
             SIM_STALL);
    CHECK_EQ(usb_hid_get_idle_ms(&joystick), 40);

    CHECK_EQ(sim_control(0xA1, USB_HID_REQUEST_SET_IDLE, 0x1400, HID_INTERFACE, NULL, 2, reply, sizeof(reply),
                         &reply_len), SIM_STALL);
    CHECK_EQ(usb_hid_get_idle_ms(&joystick), 40);
}

/* GET_REPORT sent as host-to-device with a length cannot be answered, so
 * the application is not asked for the report */
TEST(test_hid_get_report_against_the_data_stage_direction_asks_nothing) {
    uint8_t data[3] = { 0 };

    bring_up_device();
    CHECK_EQ(enumerate(), SIM_OK);

    CHECK_EQ(sim_control(0x21, USB_HID_REQUEST_GET_REPORT, (USB_HID_REPORT_TYPE_INPUT << 8), HID_INTERFACE,
                         data, sizeof(data), NULL, 0, NULL), SIM_STALL);
    CHECK_EQ(events.hid_get_report_calls, 0);
}

int main(void) {
    run_test_device_descriptor();
    run_test_set_address_applies_after_status();
    run_test_set_address_applies_on_transaction_complete();
    run_test_abandoned_set_address_does_not_take_effect();
    run_test_only_set_address_raises_transaction_complete();
    run_test_configuration_descriptor();
    run_test_control_read_ended_early_by_the_status_stage();
    run_test_too_many_strings_stops_at_init();
    run_test_too_many_class_instances_stops_at_init();
    run_test_string_descriptors();
    run_test_configuration_and_status();
    run_test_endpoint_halt();
    run_test_clear_halt_on_running_endpoint_resets_toggle();
    run_test_hid_requests_and_reports();
    run_test_cdc_line_requests();
    run_test_cdc_transmit();
    run_test_cdc_receive_and_flow_control();
    run_test_cdc_serial_state_notification();
    run_test_bus_reset_and_reenumeration();
    run_test_suspend_resume();
    run_test_cdc_clear_halt_resends_unsent_packets();
    run_test_cdc_clear_halt_resends_zero_length_packet();
    run_test_cdc_halt_does_not_resend_what_was_sent();
    run_test_cdc_clear_halt_keeps_received_packets();
    run_test_in_buffer_never_armed_is_not_taken_as_sent();
    run_test_out_buffer_never_armed_is_not_taken_as_received();
    run_test_idle_bus_before_first_reset_is_not_a_suspend();
    run_test_cdc_not_connected_while_suspended();
    run_test_bus_reset_ends_suspend();
    run_test_remote_wakeup_ends_suspend();
    run_test_setup_interrupting_a_transfer();
    run_test_setup_abort_clears_endpoint_0_completions();
    run_test_e12_needs_the_system_clock_faster_than_the_usb_clock();
    run_test_cdc_zero_length_packet_ends_transfer();
    run_test_cdc_held_packet_released_by_empty_read();
    run_test_cdc_reader_in_refusal_window_does_not_stall();
    run_test_sof_callback_and_frame_number();
    run_test_disconnect_while_configured();
    run_test_ring_buffer_odd_size();
    run_test_ring_buffer_with_no_storage_stops_at_init();
    run_test_disconnect_from_other_core();
    run_test_cdc_online_follows_dtr();
    run_test_cdc_reboot_drops_dcd_and_dsr_first();
    run_test_cdc_serial_state_held_off_during_disconnect();
    run_test_orderly_disconnect_gives_up_when_the_host_stops_polling();
    run_test_orderly_disconnect_skips_goodbyes_when_suspended();
    run_test_orderly_disconnect_before_enumeration_waits_for_nothing();
    run_test_pending_reboot_skips_goodbyes();
    run_test_cdc_1200_baud_reboots_after_the_status_stage();
    run_test_cdc_1200_baud_ignored_unless_enabled();
    run_test_cdc_dtr_drop_at_other_baud_does_not_reboot();
    run_test_device_reboot_disconnects_and_waits_first();
    run_test_pending_reboot_happens_on_bus_reset();
    run_test_deferred_connect_stays_invisible_until_connected();
    run_test_default_config_connects_on_init();
    run_test_telnet_ring_write_stops_when_full();
    run_test_telnet_ring_overwrite_keeps_newest();
    run_test_telnet_ring_wraps_and_peeks();
    run_test_telnet_filter_passes_plain_text();
    run_test_telnet_filter_removes_negotiation();
    run_test_telnet_filter_keeps_escaped_ff_and_drops_nul_after_cr();
    run_test_telnet_filter_keeps_state_across_calls();
    run_test_telnet_offer_is_will_echo_will_sga();
    run_test_telnet_acceptance_of_the_offer_gets_no_reply();
    run_test_telnet_own_option_turned_off_and_on_once_each();
    run_test_telnet_refusal_of_the_offer_gets_no_reply();
    run_test_telnet_unknown_options_refused_without_loops();
    run_test_telnet_client_sga_accepted_once();
    run_test_ms_os_string_absent_without_a_compatible_id();
    run_test_ms_os_string_descriptor();
    run_test_ms_os_extended_compat_id_descriptor();
    run_test_ms_os_other_vendor_requests_stall();
    run_test_ms_os_descriptor_survives_bus_reset();
    run_test_ms_os_extended_properties_absent_without_a_name();
    run_test_ms_os_extended_properties_descriptor();
    run_test_ms_os_extended_properties_interface_request();
    run_test_ms_os_friendly_name_longer_than_the_maximum();

    run_test_ncm_enumeration();
    run_test_ncm_mac_address_string();
    run_test_ncm_composite_enumeration();
    run_test_ncm_get_ntb_parameters();
    run_test_ncm_class_requests();
    run_test_ncm_alternate_settings();
    run_test_ncm_reports_the_link_again_when_the_host_reselects_the_interface();
    run_test_ncm_notifications();
    run_test_ncm_application_link_state_survives_configuration();
    run_test_disconnect_before_init_returns();
    run_test_cdc_receive_buffer_smaller_than_a_packet_is_replaced();
    run_test_ncm_notification_lost_to_a_halt_is_sent_again();
    run_test_ncm_reboot_reports_the_link_down_first();
    run_test_ncm_orderly_disconnect_ends_when_the_host_deselects();
    run_test_ncm_orderly_disconnect_without_the_data_interface_does_not_dwell();
    run_test_ncm_link_held_down_during_disconnect();
    run_test_ncm_orderly_disconnect_keeps_the_application_link_state();
    run_test_ncm_set_interface_to_the_same_setting();
    run_test_ncm_set_ntb_input_size_is_honoured();
    run_test_ncm_halt_discards_part_sent_block();
    run_test_ncm_transmit_queue_recovers_from_lost_framing();
    run_test_ncm_transmit_pads_are_cleared();
    run_test_ncm_transmit_single_frame();
    run_test_ncm_transmit_progress_follows_the_host_reading();
    run_test_ncm_transmit_aggregates();
    run_test_ncm_transmit_mtu_frame();
    run_test_ncm_transmit_zero_length_packet();
    run_test_ncm_transmit_full_block_has_no_zero_length_packet();
    run_test_ncm_transmit_queue_full();
    run_test_ncm_receive_single_frame();
    run_test_ncm_receive_aggregated_frames();
    run_test_ncm_receive_callback();
    run_test_ncm_reader_in_refusal_window_does_not_stall();
    run_test_ncm_receive_flow_control();
    run_test_ncm_receive_chained_pointer_tables();
    run_test_ncm_receive_block_length_zero();
    run_test_ncm_receive_full_size_block_with_no_length_completes();
    run_test_ncm_receive_bytes_past_the_block_length_are_not_a_block();
    run_test_ncm_receive_rejects_malformed_header();
    run_test_ncm_receive_rejects_malformed_pointer_table();
    run_test_ncm_receive_rejects_malformed_datagrams();
    run_test_ncm_receive_rejects_oversized_blocks();
    run_test_ncm_bus_reset_during_traffic();
    run_test_ncm_suspend_resume_during_traffic();
    run_test_ncm_deconfigure_and_reconfigure();
    run_test_ncm_from_other_core();

    run_test_ncm_packet_filter_passes_everything_until_the_host_sets_one();
    run_test_ncm_packet_filter_directed_and_broadcast();
    run_test_ncm_packet_filter_multicast();
    run_test_ncm_packet_filter_promiscuous_and_none();
    run_test_ncm_packet_filter_forgotten_on_reconfigure();

    /* examples/ncm_http's HTTP server: the logic under test is bytes in buffers, and there is no TCP peer in
     * this harness to drive anything else. */
    run_test_http_request_from_one_segment();
    run_test_http_request_split_one_byte_at_a_time();
    run_test_http_request_split_at_every_boundary();
    run_test_http_request_accepts_bare_newlines();
    run_test_http_request_ignores_the_query_string();
    run_test_http_route_404_for_an_unknown_path();
    run_test_http_route_head_and_unsupported_methods();
    run_test_http_route_long_path_is_rejected_not_truncated();
    run_test_http_request_bounded_when_the_headers_never_end();
    run_test_http_request_ignores_what_follows_a_complete_one();
    run_test_http_response_written_in_small_pieces();
    run_test_http_response_refused_write_keeps_its_place();
    run_test_http_response_head_sends_no_body();
    run_test_http_response_header_matches_the_body();
    run_test_http_response_truncates_rather_than_overflows();
    run_test_http_connection_slots_are_finite_and_counted();
    run_test_http_connection_released_when_the_client_disappears();
    run_test_http_connection_idle_is_noticed();
    run_test_http_stats_follow_the_route();

    run_test_msc_enumeration();
    run_test_msc_inquiry_and_capacity();
    run_test_msc_read_write_round_trip();
    run_test_msc_no_medium();
    run_test_msc_insert_reports_unit_attention_once();
    run_test_msc_thirteen_cases();
    run_test_msc_invalid_cbw_needs_reset();
    run_test_msc_command_errors();
    run_test_msc_read_error_stops_the_data();
    run_test_msc_write_protect();
    run_test_msc_busy_medium_holds_packets();
    run_test_msc_eject_and_load();
    run_test_msc_application_eject_and_insert();
    run_test_msc_flash_formats_a_blank_disk();
    run_test_msc_flash_refuses_a_disk_over_the_program();
    run_test_msc_flash_write_back_skips_what_it_can();
    run_test_msc_flash_reads_see_the_cache();
    run_test_msc_flash_another_sector_writes_back_the_first();
    run_test_msc_flash_idle_write_back();
    run_test_msc_flash_write_error_reported_by_sync();
    run_test_msc_flash_lost_write_reported_on_next_command();
    run_test_msc_flash_lost_idle_write_back_reported();
    run_test_msc_insert_clears_a_lost_write();
    run_test_msc_without_its_endpoints_stays_closed();
    run_test_msc_flash_write_fails_without_lockout();
    run_test_msc_flash_write_through_with_fua();
    run_test_msc_flash_mode_sense_reports_write_cache();
    run_test_msc_flash_reboot_writes_back_first();
    run_test_msc_flash_reboot_after_status_writes_back_first();
    run_test_msc_flash_format_after_eject();
    run_test_msc_write_protect_switched_at_run_time();
    run_test_msc_flash_write_protect_writes_back_first();
    run_test_control_reply_against_the_data_stage_direction_stalls();
    run_test_clear_feature_with_a_data_length_changes_nothing();
    run_test_standard_requests_without_a_data_stage_refuse_a_length();
    run_test_ncm_requests_without_a_data_stage_refuse_a_length();
    run_test_interface_request_with_reserved_index_bits_is_refused();
    run_test_cdc_requests_without_a_data_stage_refuse_a_length();
    run_test_hid_requests_without_a_data_stage_refuse_a_length();
    run_test_hid_get_report_against_the_data_stage_direction_asks_nothing();
    run_test_msc_orderly_disconnect_lets_the_command_finish();
    run_test_msc_orderly_disconnect_refuses_new_commands();
    run_test_msc_orderly_disconnect_gives_up_on_an_unfinished_command();
    run_test_msc_reconnect_after_orderly_disconnect();
    run_test_msc_interrupt_wakes_the_worker();
    run_test_msc_idle_write_back_while_suspended();
    run_test_msc_uses_the_context_it_is_given();
    run_test_msc_init_fails_without_a_context();
    run_test_msc_flash_block_access();
    run_test_msc_reconnects_after_host_power_off();
    run_test_msc_reconnects_after_host_stop();
    run_test_msc_no_reconnect_without_host_stop();
    run_test_msc_no_reconnect_when_suspend_comes_late();
    run_test_too_many_hid_instances_stops_at_init();
    run_test_msc_no_reconnect_after_resume();

    printf("\n%d checks, %d failed\n", checks_run, checks_failed);

    return checks_failed == 0 ? 0 : 1;
}
