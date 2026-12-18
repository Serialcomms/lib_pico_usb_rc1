/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Mass storage class driver: Bulk-Only Transport 1.0 carrying SCSI (SPC-2 /
 * SBC-2 subset) for one logical unit.
 *
 * Each command is a Command Block Wrapper (CBW) on the bulk OUT endpoint,
 * an optional data phase, and a Command Status Wrapper (CSW) on bulk IN.
 * When the host and the device disagree about the data phase, the
 * "thirteen cases" of BOT section 6.7 decide what happens; here they come
 * down to two rules:
 *
 *   - a data phase in the wrong direction, or longer than the host allows,
 *     is a phase error, with no data (or the host's share of it) moved
 *   - a data phase shorter than the host expected ends with the endpoint
 *     in the host's direction halted, and the CSW reports the residue
 *
 * The interrupt handler runs the whole protocol. The medium's slow work is
 * done by a worker in an async context (pico/async_context.h), woken from
 * the interrupt: a write the medium cannot take yet holds the OUT packet,
 * and a command that must write back first (SYNCHRONIZE CACHE, a WRITE
 * with FUA, an eject) holds the CSW, until the worker has run. With the
 * default threadsafe-background context the worker runs in a low-priority
 * interrupt, so the application has nothing to call.
 */

#include <string.h>

#include "usb_msc.h"
#include "usb_class.h"
#include "usb_device.h"
#include "../core/usb_platform.h"

/* ------------------------------------------------------------------------- */
/* Bulk-Only Transport                                                       */
/* ------------------------------------------------------------------------- */

#define CBW_SIGNATURE           0x43425355u     /* "USBC" */
#define CSW_SIGNATURE           0x53425355u     /* "USBS" */
#define CBW_SIZE                31u
#define CSW_SIZE                13u
#define CBW_FLAG_IN             0x80u
#define CBW_MAX_CB_LENGTH       16u

#define CSW_PASSED              0x00
#define CSW_FAILED              0x01
#define CSW_PHASE_ERROR         0x02

#define BULK_PACKET_SIZE        64u

enum {
    PHASE_IDLE = 0,             /* waiting for a CBW */
    PHASE_DATA_IN,
    PHASE_DATA_OUT,
    PHASE_STALL_IN,             /* data ended early: halt IN once it drains */
    PHASE_FLUSH,                /* waiting for the service to write back */
    PHASE_STATUS,               /* CSW to send */
    PHASE_NEED_RESET,           /* invalid CBW: halted until reset recovery */
};

/* ------------------------------------------------------------------------- */
/* SCSI                                                                      */
/* ------------------------------------------------------------------------- */

#define SCSI_TEST_UNIT_READY            0x00
#define SCSI_REQUEST_SENSE              0x03
#define SCSI_INQUIRY                    0x12
#define SCSI_MODE_SENSE_6               0x1A
#define SCSI_START_STOP_UNIT            0x1B
#define SCSI_PREVENT_ALLOW_REMOVAL      0x1E
#define SCSI_READ_FORMAT_CAPACITIES     0x23
#define SCSI_READ_CAPACITY_10           0x25
#define SCSI_READ_10                    0x28
#define SCSI_WRITE_10                   0x2A
#define SCSI_VERIFY_10                  0x2F
#define SCSI_SYNCHRONIZE_CACHE_10       0x35
#define SCSI_MODE_SENSE_10              0x5A

#define SENSE_NONE                      0x00
#define SENSE_NOT_READY                 0x02
#define SENSE_MEDIUM_ERROR              0x03
#define SENSE_ILLEGAL_REQUEST           0x05
#define SENSE_UNIT_ATTENTION            0x06
#define SENSE_DATA_PROTECT              0x07

/* Additional sense code, qualifier */
#define ASC_WRITE_ERROR                 0x0C, 0x00
#define ASC_UNRECOVERED_READ_ERROR      0x11, 0x00
#define ASC_INVALID_COMMAND             0x20, 0x00
#define ASC_LBA_OUT_OF_RANGE            0x21, 0x00
#define ASC_INVALID_FIELD_IN_CDB        0x24, 0x00
#define ASC_LUN_NOT_SUPPORTED           0x25, 0x00
#define ASC_WRITE_PROTECTED             0x27, 0x00
#define ASC_MEDIUM_CHANGED              0x28, 0x00
#define ASC_SAVING_NOT_SUPPORTED        0x39, 0x00
#define ASC_MEDIUM_NOT_PRESENT          0x3A, 0x00
#define ASC_REMOVAL_PREVENTED           0x53, 0x02

#define INQUIRY_LENGTH                  36u
#define REQUEST_SENSE_LENGTH            18u
#define CACHING_PAGE                    0x08
#define ALL_PAGES                       0x3F
#define CACHING_PAGE_LENGTH             20u
#define MODE_PAGE_CONTROL_CHANGEABLE    1u
#define MODE_PAGE_CONTROL_SAVED         3u
#define VPD_SUPPORTED_PAGES             0x00
#define VPD_UNIT_SERIAL_NUMBER          0x80
#define VPD_SERIAL_MAX                  32u

/* ------------------------------------------------------------------------- */
/* Byte order                                                                */
/* ------------------------------------------------------------------------- */

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static void put_le32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t) value;
    p[1] = (uint8_t) (value >> 8);
    p[2] = (uint8_t) (value >> 16);
    p[3] = (uint8_t) (value >> 24);
}

static uint16_t get_be16(const uint8_t *p) {
    return (uint16_t) ((p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

static void put_be16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t) (value >> 8);
    p[1] = (uint8_t) value;
}

static void put_be32(uint8_t *p, uint32_t value) {
    p[0] = (uint8_t) (value >> 24);
    p[1] = (uint8_t) (value >> 16);
    p[2] = (uint8_t) (value >> 8);
    p[3] = (uint8_t) value;
}

static uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/* ------------------------------------------------------------------------- */
/* Medium                                                                    */
/* ------------------------------------------------------------------------- */

static bool medium_clean(const usb_msc_t *msc) {
    const usb_msc_medium_ops_t *ops = msc->medium.ops;

    return ops == NULL || ops->clean == NULL || ops->clean(msc->medium.context);
}

static bool medium_write_back(const usb_msc_t *msc) {
    return medium_clean(msc) || msc->medium.ops->task(msc->medium.context, true);
}

/* Asked after each task(): consumes the medium's report */
static bool medium_write_lost(const usb_msc_t *msc) {
    const usb_msc_medium_ops_t *ops = msc->medium.ops;

    return ops != NULL && ops->write_lost != NULL && ops->write_lost(msc->medium.context);
}

/* In the worker: data the host was told had been written is gone. The
 * host hears of it on its next command (report_deferred_error()). */
static void note_lost_write(usb_msc_t *msc) {
    if (medium_write_lost(msc)) {
        msc->stats.deferred_errors++;
        msc->deferred_error = true;
    }
}

/* ------------------------------------------------------------------------- */
/* Status                                                                    */
/* ------------------------------------------------------------------------- */

static void set_sense(usb_msc_t *msc, uint8_t key, uint8_t code, uint8_t qualifier) {
    msc->sense_key = key;
    msc->sense_code = code;
    msc->sense_qualifier = qualifier;
}

static void command_failed(usb_msc_t *msc, uint8_t key, uint8_t code, uint8_t qualifier) {
    set_sense(msc, key, code, qualifier);
    msc->status = CSW_FAILED;
    msc->stats.failed++;
}

static void send_csw(usb_msc_t *msc) {
    usb_endpoint_t *in = msc->in_ep;
    usb_endpoint_t *out = msc->out_ep;
    uint8_t csw[CSW_SIZE];

    if (in == NULL || usb_endpoint_in_free_buffers(in) == 0) {
        return;                             /* in_ready() tries again */
    }

    put_le32(csw, CSW_SIGNATURE);
    put_le32(csw + 4, msc->tag);
    put_le32(csw + 8, msc->host_length > msc->done ? msc->host_length - msc->done : 0);
    csw[12] = msc->status;

    if (!usb_endpoint_write(in, csw, CSW_SIZE)) {
        return;
    }

    msc->phase = PHASE_IDLE;

    /* A CBW that arrived early was held: take it now */
    if (out != NULL && usb_endpoint_out_is_held(out)) {
        usb_endpoint_out_resume(out);
    }
}

static void enter_status(usb_msc_t *msc) {
    msc->phase = PHASE_STATUS;
    send_csw(msc);
}

/* Write-back is the task's job: hold the CSW until it reports */
static void wake_service(usb_msc_t *msc);

static void enter_flush(usb_msc_t *msc) {
    msc->flush_done = false;
    usb_memory_barrier();
    msc->flush_requested = true;
    msc->phase = PHASE_FLUSH;
    wake_service(msc);
}

static void finish_command(usb_msc_t *msc) {
    if (msc->flush_before_status && msc->status == CSW_PASSED) {
        enter_flush(msc);
    } else {
        enter_status(msc);
    }
}

static void count_blocks(usb_msc_t *msc) {
    if (!msc->from_medium) {
        return;
    }

    if (msc->host_in) {
        msc->stats.blocks_read += msc->done / USB_MSC_BLOCK_SIZE;
    } else if (msc->done > 0) {
        msc->stats.blocks_written += msc->done / USB_MSC_BLOCK_SIZE;
        wake_service(msc);                  /* starts the idle write-back */
    }
}

/* IN halts only once what is queued has gone, or the halt would discard
 * it; in_ready() comes back here as each buffer completes */
static void stall_in_when_drained(usb_msc_t *msc) {
    usb_endpoint_t *in = msc->in_ep;

    if (in != NULL && !usb_endpoint_in_is_idle(in)) {
        msc->phase = PHASE_STALL_IN;
        return;
    }

    usb_endpoint_set_halt(in, true);
    finish_command(msc);
}

/* The device has moved all it is going to. Less than the host expected
 * ends with its endpoint halted (BOT cases 4, 5, 9, 11). */
static void end_data_phase(usb_msc_t *msc) {
    count_blocks(msc);

    if (msc->done >= msc->host_length) {
        finish_command(msc);
        return;
    }

    if (msc->host_in) {
        stall_in_when_drained(msc);
        return;
    }

    usb_endpoint_set_halt(msc->out_ep, true);
    finish_command(msc);
}

static void phase_error(usb_msc_t *msc) {
    msc->status = CSW_PHASE_ERROR;
    msc->stats.phase_errors++;
}

/* ------------------------------------------------------------------------- */
/* Data phase                                                                */
/* ------------------------------------------------------------------------- */

static void pump_in(usb_msc_t *msc);

/* The device intends to move length bytes (0 for none). Checked against
 * the CBW: a wrong direction (cases 8, 10) or a host that expects nothing
 * (cases 2, 3) is a phase error with no data, a host that allows less
 * (cases 7, 13) gets its share and a phase error. */
static void start_data(usb_msc_t *msc, bool device_in, uint32_t length) {
    msc->done = 0;
    msc->length = 0;

    if (length != 0 && (msc->host_length == 0 || msc->host_in != device_in)) {
        phase_error(msc);
        length = 0;
    }

    if (length > msc->host_length) {
        phase_error(msc);
        length = msc->host_length;
    }

    if (length == 0) {
        end_data_phase(msc);
        return;
    }

    msc->length = length;
    msc->packet_used = 0;

    if (device_in) {
        msc->phase = PHASE_DATA_IN;
        pump_in(msc);
    } else {
        msc->phase = PHASE_DATA_OUT;
    }
}

static void no_data(usb_msc_t *msc) {
    start_data(msc, false, 0);
}

static void fail(usb_msc_t *msc, uint8_t key, uint8_t code, uint8_t qualifier) {
    command_failed(msc, key, code, qualifier);
    no_data(msc);
}

/* A reply built in msc->response, cut to the CDB's allocation length */
static void respond(usb_msc_t *msc, uint32_t length, uint32_t allocation_length) {
    msc->from_medium = false;
    start_data(msc, true, min_u32(length, allocation_length));
}

/* The data stops early: report how far it got */
static void abandon_data(usb_msc_t *msc, uint8_t key, uint8_t code, uint8_t qualifier) {
    command_failed(msc, key, code, qualifier);
    msc->length = msc->done;
    end_data_phase(msc);
}

/* Bytes that fit in the current block, from done onwards */
static uint16_t block_chunk(const usb_msc_t *msc, uint32_t wanted) {
    uint32_t offset = msc->done % USB_MSC_BLOCK_SIZE;

    return (uint16_t) min_u32(wanted, USB_MSC_BLOCK_SIZE - offset);
}

static bool read_medium(usb_msc_t *msc, uint8_t *packet, uint16_t len) {
    uint16_t filled = 0;

    while (filled < len) {
        uint32_t position = msc->done + filled;
        uint32_t lba = msc->lba + position / USB_MSC_BLOCK_SIZE;
        uint16_t offset = (uint16_t) (position % USB_MSC_BLOCK_SIZE);
        uint16_t chunk = (uint16_t) min_u32(len - filled, USB_MSC_BLOCK_SIZE - offset);

        if (!msc->present || !msc->medium.ops->read(msc->medium.context, lba, offset, packet + filled, chunk)) {
            return false;
        }
        filled = (uint16_t) (filled + chunk);
    }

    return true;
}

static bool fill_in_packet(usb_msc_t *msc, uint8_t *packet, uint16_t len) {
    if (msc->from_medium) {
        return read_medium(msc, packet, len);
    }

    memcpy(packet, msc->response + msc->done, len);
    return true;
}

static void pump_in(usb_msc_t *msc) {
    usb_endpoint_t *in = msc->in_ep;
    uint8_t packet[BULK_PACKET_SIZE];

    if (!msc->configured) {
        return;
    }

    while (msc->phase == PHASE_DATA_IN && msc->done < msc->length && usb_endpoint_in_free_buffers(in) > 0) {
        uint16_t len = (uint16_t) min_u32(msc->length - msc->done, BULK_PACKET_SIZE);

        if (!fill_in_packet(msc, packet, len)) {
            abandon_data(msc, SENSE_MEDIUM_ERROR, ASC_UNRECOVERED_READ_ERROR);
            return;
        }

        if (!usb_endpoint_write(in, packet, len)) {
            return;
        }
        msc->done += len;
    }

    if (msc->phase == PHASE_DATA_IN && msc->done >= msc->length) {
        end_data_phase(msc);
    }
}

/* Feed one OUT packet to the medium, from where a held copy left off.
 * Returns false to hold it until the service has run. */
static bool take_out_packet(usb_msc_t *msc, const uint8_t *data, uint16_t len) {
    while (msc->packet_used < len && msc->done < msc->length) {
        uint32_t lba = msc->lba + msc->done / USB_MSC_BLOCK_SIZE;
        uint16_t offset = (uint16_t) (msc->done % USB_MSC_BLOCK_SIZE);
        uint16_t chunk = block_chunk(msc, min_u32(len - msc->packet_used, msc->length - msc->done));
        usb_msc_io_t result = USB_MSC_IO_ERROR;

        if (msc->present) {
            result = msc->medium.ops->write(msc->medium.context, lba, offset, data + msc->packet_used, chunk);
        }

        if (result == USB_MSC_IO_BUSY) {
            msc->resume_needed = true;
            wake_service(msc);
            return false;
        }

        if (result == USB_MSC_IO_ERROR) {
            msc->packet_used = 0;
            abandon_data(msc, SENSE_MEDIUM_ERROR, ASC_WRITE_ERROR);
            return true;
        }

        msc->packet_used = (uint16_t) (msc->packet_used + chunk);
        msc->done += chunk;
        msc->last_write_us = usb_time_us();
    }

    msc->packet_used = 0;

    if (msc->done >= msc->length) {
        end_data_phase(msc);
    }

    return true;
}

/* ------------------------------------------------------------------------- */
/* SCSI commands                                                             */
/* ------------------------------------------------------------------------- */

/* During an orderly disconnect the medium is as good as gone: nothing
 * more is written to a cache that has been, or is being, written back */
static bool medium_ready(usb_msc_t *msc) {
    if (!msc->present || msc->detaching) {
        fail(msc, SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT);
        return false;
    }
    return true;
}

static void copy_padded(uint8_t *dest, const char *text, size_t width) {
    size_t len = text != NULL ? strlen(text) : 0;

    memset(dest, ' ', width);
    memcpy(dest, text, len < width ? len : width);
}

static void test_unit_ready(usb_msc_t *msc) {
    if (medium_ready(msc)) {
        no_data(msc);
    }
}

static void request_sense(usb_msc_t *msc, const uint8_t *cb) {
    uint8_t *r = msc->response;

    memset(r, 0, REQUEST_SENSE_LENGTH);
    r[0] = 0x70;                            /* current error, fixed format */
    r[2] = msc->sense_key;
    r[7] = REQUEST_SENSE_LENGTH - 8;
    r[12] = msc->sense_code;
    r[13] = msc->sense_qualifier;

    set_sense(msc, SENSE_NONE, 0, 0);
    respond(msc, REQUEST_SENSE_LENGTH, cb[4]);
}

static void standard_inquiry(usb_msc_t *msc, uint32_t allocation_length) {
    uint8_t *r = msc->response;

    memset(r, 0, INQUIRY_LENGTH);
    r[0] = 0x00;                            /* direct access block device */
    r[1] = msc->config.fixed ? 0x00 : 0x80; /* RMB */
    r[2] = 0x04;                            /* SPC-2 */
    r[3] = 0x02;                            /* response data format */
    r[4] = INQUIRY_LENGTH - 5;
    copy_padded(r + 8, msc->config.vendor, 8);
    copy_padded(r + 16, msc->config.product, 16);
    copy_padded(r + 32, msc->config.revision, 4);

    respond(msc, INQUIRY_LENGTH, allocation_length);
}

static void vital_product_data(usb_msc_t *msc, uint8_t page, uint32_t allocation_length) {
    uint8_t *r = msc->response;
    bool has_serial = msc->config.serial != NULL;

    memset(r, 0, 4);

    if (page == VPD_SUPPORTED_PAGES) {
        r[3] = has_serial ? 2 : 1;
        r[4] = VPD_SUPPORTED_PAGES;
        r[5] = VPD_UNIT_SERIAL_NUMBER;
        respond(msc, 4u + r[3], allocation_length);
        return;
    }

    if (page == VPD_UNIT_SERIAL_NUMBER && has_serial) {
        size_t len = strlen(msc->config.serial);

        len = len < VPD_SERIAL_MAX ? len : VPD_SERIAL_MAX;
        r[1] = VPD_UNIT_SERIAL_NUMBER;
        r[3] = (uint8_t) len;
        memcpy(r + 4, msc->config.serial, len);
        respond(msc, 4u + (uint32_t) len, allocation_length);
        return;
    }

    fail(msc, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
}

static void inquiry(usb_msc_t *msc, const uint8_t *cb) {
    uint32_t allocation_length = get_be16(cb + 3);

    if (cb[1] & 0x01) {
        vital_product_data(msc, cb[2], allocation_length);
    } else {
        standard_inquiry(msc, allocation_length);
    }
}

static bool write_back_cache(const usb_msc_t *msc) {
    return msc->medium.ops != NULL && msc->medium.ops->clean != NULL;
}

/* Caching mode page: WCE set for a write-back medium, so that a host that
 * reads it sends SYNCHRONIZE CACHE */
static void caching_page(const usb_msc_t *msc, uint8_t *page, uint8_t control) {
    memset(page, 0, CACHING_PAGE_LENGTH);
    page[0] = CACHING_PAGE;
    page[1] = CACHING_PAGE_LENGTH - 2;

    if (control != MODE_PAGE_CONTROL_CHANGEABLE && write_back_cache(msc)) {
        page[2] = 0x04;                     /* WCE */
    }
}

static void mode_sense(usb_msc_t *msc, const uint8_t *cb, bool ten_byte) {
    uint8_t page = cb[2] & 0x3F;
    uint8_t control = (uint8_t) (cb[2] >> 6);
    uint32_t header = ten_byte ? 8u : 4u;
    uint32_t allocation_length = ten_byte ? get_be16(cb + 7) : cb[4];
    uint8_t write_protect = (msc->present && msc->medium.read_only) ? 0x80 : 0x00;
    uint8_t *r = msc->response;
    uint32_t total;

    if (control == MODE_PAGE_CONTROL_SAVED) {
        fail(msc, SENSE_ILLEGAL_REQUEST, ASC_SAVING_NOT_SUPPORTED);
        return;
    }

    if (page != CACHING_PAGE && page != ALL_PAGES) {
        fail(msc, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
        return;
    }

    total = header + CACHING_PAGE_LENGTH;
    memset(r, 0, header);
    caching_page(msc, r + header, control);

    if (ten_byte) {
        put_be16(r, (uint16_t) (total - 2));
        r[3] = write_protect;
    } else {
        r[0] = (uint8_t) (total - 1);
        r[2] = write_protect;
    }

    respond(msc, total, allocation_length);
}

static void host_eject(usb_msc_t *msc) {
    if (msc->prevent_removal && !msc->config.fixed) {
        fail(msc, SENSE_ILLEGAL_REQUEST, ASC_REMOVAL_PREVENTED);
        return;
    }

    if (msc->present) {
        msc->flush_before_status = true;
        msc->eject_after_flush = true;
    }
    no_data(msc);
}

/* Loading again only undoes the host's own eject */
static void host_load(usb_msc_t *msc) {
    if (msc->ejected_by_host && msc->medium.ops != NULL) {
        msc->ejected_by_host = false;
        msc->present = true;
    }
    no_data(msc);
}

/* A desktop's power-off sends this just before it disables the port */
static void note_host_stop(usb_msc_t *msc, bool start) {
    msc->host_stopped = !start;
    msc->host_stopped_us = usb_time_us();
}

static void start_stop_unit(usb_msc_t *msc, const uint8_t *cb) {
    bool load_eject = (cb[4] & 0x02) != 0;
    bool start = (cb[4] & 0x01) != 0;

    note_host_stop(msc, start);

    if (load_eject && !start) {
        host_eject(msc);
    } else if (load_eject) {
        host_load(msc);
    } else {
        msc->flush_before_status = !start && msc->present;
        no_data(msc);
    }
}

static void prevent_allow_removal(usb_msc_t *msc, const uint8_t *cb) {
    msc->prevent_removal = (cb[4] & 0x01) != 0;
    no_data(msc);
}

static void read_format_capacities(usb_msc_t *msc, const uint8_t *cb) {
    uint8_t *r = msc->response;

    memset(r, 0, 12);
    r[3] = 8;                               /* capacity list length */
    put_be32(r + 4, msc->present ? msc->medium.block_count : 0);
    r[8] = msc->present ? 0x02 : 0x03;      /* formatted media / no media */
    r[10] = (uint8_t) (USB_MSC_BLOCK_SIZE >> 8);
    r[11] = (uint8_t) USB_MSC_BLOCK_SIZE;

    respond(msc, 12, get_be16(cb + 7));
}

static void read_capacity(usb_msc_t *msc) {
    if (!medium_ready(msc)) {
        return;
    }

    put_be32(msc->response, msc->medium.block_count - 1);
    put_be32(msc->response + 4, USB_MSC_BLOCK_SIZE);
    respond(msc, 8, 8);
}

/* READ(10), WRITE(10), VERIFY(10): the range is checked before anything moves */
static bool block_range_valid(usb_msc_t *msc, const uint8_t *cb, uint32_t *lba, uint32_t *count) {
    *lba = get_be32(cb + 2);
    *count = get_be16(cb + 7);

    if (!medium_ready(msc)) {
        return false;
    }

    if (*lba > msc->medium.block_count || *count > msc->medium.block_count - *lba) {
        fail(msc, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE);
        return false;
    }

    return true;
}

static void read_10(usb_msc_t *msc, const uint8_t *cb) {
    uint32_t lba;
    uint32_t count;

    if (!block_range_valid(msc, cb, &lba, &count)) {
        return;
    }

    msc->lba = lba;
    msc->from_medium = true;
    start_data(msc, true, count * USB_MSC_BLOCK_SIZE);
}

static void write_10(usb_msc_t *msc, const uint8_t *cb) {
    uint32_t lba;
    uint32_t count;

    if (!block_range_valid(msc, cb, &lba, &count)) {
        return;
    }

    if (msc->medium.read_only) {
        fail(msc, SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED);
        return;
    }

    msc->lba = lba;
    msc->from_medium = true;
    msc->flush_before_status = (cb[1] & 0x08) != 0;     /* FUA */
    start_data(msc, false, count * USB_MSC_BLOCK_SIZE);
}

/* Without BYTCHK there is nothing to compare: the range check is it */
static void verify_10(usb_msc_t *msc, const uint8_t *cb) {
    uint32_t lba;
    uint32_t count;

    if (cb[1] & 0x02) {
        fail(msc, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB);
        return;
    }

    if (block_range_valid(msc, cb, &lba, &count)) {
        no_data(msc);
    }
}

static void synchronize_cache(usb_msc_t *msc) {
    msc->flush_before_status = msc->present;
    no_data(msc);
}

static void dispatch(usb_msc_t *msc, const uint8_t *cb) {
    switch (cb[0]) {
        case SCSI_TEST_UNIT_READY:          test_unit_ready(msc);                   break;
        case SCSI_REQUEST_SENSE:            request_sense(msc, cb);                 break;
        case SCSI_INQUIRY:                  inquiry(msc, cb);                       break;
        case SCSI_MODE_SENSE_6:             mode_sense(msc, cb, false);             break;
        case SCSI_MODE_SENSE_10:            mode_sense(msc, cb, true);              break;
        case SCSI_START_STOP_UNIT:          start_stop_unit(msc, cb);               break;
        case SCSI_PREVENT_ALLOW_REMOVAL:    prevent_allow_removal(msc, cb);         break;
        case SCSI_READ_FORMAT_CAPACITIES:   read_format_capacities(msc, cb);        break;
        case SCSI_READ_CAPACITY_10:         read_capacity(msc);                     break;
        case SCSI_READ_10:                  read_10(msc, cb);                       break;
        case SCSI_WRITE_10:                 write_10(msc, cb);                      break;
        case SCSI_VERIFY_10:                verify_10(msc, cb);                     break;
        case SCSI_SYNCHRONIZE_CACHE_10:     synchronize_cache(msc);                 break;
        default:            fail(msc, SENSE_ILLEGAL_REQUEST, ASC_INVALID_COMMAND);  break;
    }
}

/* A medium change is reported once, to any command but INQUIRY and
 * REQUEST SENSE (SPC-2 5.6.5) */
static bool report_unit_attention(usb_msc_t *msc, uint8_t opcode) {
    if (!msc->unit_attention || opcode == SCSI_INQUIRY || opcode == SCSI_REQUEST_SENSE) {
        return false;
    }

    msc->unit_attention = false;
    fail(msc, SENSE_UNIT_ATTENTION, ASC_MEDIUM_CHANGED);
    return true;
}

/* A write-back that failed after the host was told the data was written
 * (a move to another sector, an idle write-back) is reported once, in the
 * same way, to the next command after any UNIT ATTENTION. The command is
 * not carried out; the host retries it. */
static bool report_deferred_error(usb_msc_t *msc, uint8_t opcode) {
    if (!msc->deferred_error || opcode == SCSI_INQUIRY || opcode == SCSI_REQUEST_SENSE) {
        return false;
    }

    msc->deferred_error = false;
    fail(msc, SENSE_MEDIUM_ERROR, ASC_WRITE_ERROR);
    return true;
}

static void scsi_command(usb_msc_t *msc, const uint8_t *cb, uint8_t lun) {
    msc->stats.commands++;

    if (cb[0] != SCSI_REQUEST_SENSE) {
        set_sense(msc, SENSE_NONE, 0, 0);
    }

    if (lun != 0) {
        fail(msc, SENSE_ILLEGAL_REQUEST, ASC_LUN_NOT_SUPPORTED);
        return;
    }

    if (!report_unit_attention(msc, cb[0]) && !report_deferred_error(msc, cb[0])) {
        dispatch(msc, cb);
    }
}

/* ------------------------------------------------------------------------- */
/* Command Block Wrapper                                                     */
/* ------------------------------------------------------------------------- */

/* Not valid, or not meaningful: halt both endpoints until the host's reset
 * recovery (BOT 6.6.1). The halts are put back if the host clears them
 * without the reset. */
static void enter_need_reset(usb_msc_t *msc) {
    msc->stats.invalid_cbws++;
    msc->phase = PHASE_NEED_RESET;
    usb_endpoint_set_halt(msc->in_ep, true);
    usb_endpoint_set_halt(msc->out_ep, true);
}

static bool cbw_valid(const uint8_t *data, uint16_t len) {
    return len == CBW_SIZE && get_le32(data) == CBW_SIGNATURE && data[14] >= 1 && data[14] <= CBW_MAX_CB_LENGTH;
}

static void start_command(usb_msc_t *msc, const uint8_t *cbw) {
    msc->tag = get_le32(cbw + 4);
    msc->host_length = get_le32(cbw + 8);
    msc->host_in = (cbw[12] & CBW_FLAG_IN) != 0;
    msc->status = CSW_PASSED;
    msc->done = 0;
    msc->length = 0;
    msc->from_medium = false;
    msc->flush_before_status = false;
    msc->eject_after_flush = false;

    scsi_command(msc, cbw + 15, cbw[13] & 0x0F);
}

/* ------------------------------------------------------------------------- */
/* Endpoints                                                                 */
/* ------------------------------------------------------------------------- */

static void complete_flush(usb_msc_t *msc) {
    msc->flush_done = false;

    if (msc->flush_failed) {
        command_failed(msc, SENSE_MEDIUM_ERROR, ASC_WRITE_ERROR);
    } else if (msc->eject_after_flush) {
        msc->present = false;
        msc->ejected_by_host = true;
    }

    enter_status(msc);
}

static void in_ready(usb_endpoint_t *ep, void *context) {
    usb_msc_t *msc = context;

    switch (msc->phase) {
        case PHASE_DATA_IN:
            pump_in(msc);
            break;

        case PHASE_STALL_IN:
            stall_in_when_drained(msc);
            break;

        case PHASE_FLUSH:
            if (msc->flush_done) {
                usb_memory_barrier();
                complete_flush(msc);
            }
            break;

        case PHASE_STATUS:
            send_csw(msc);
            break;

        case PHASE_NEED_RESET:
            usb_endpoint_set_halt(ep, true);
            break;

        default:
            break;
    }
}

static bool out_packet(usb_endpoint_t *ep, void *context, const uint8_t *data, uint16_t len) {
    usb_msc_t *msc = context;

    switch (msc->phase) {
        case PHASE_IDLE:
            if (cbw_valid(data, len)) {
                start_command(msc, data);
            } else {
                enter_need_reset(msc);
            }
            return true;

        case PHASE_DATA_OUT:
            return take_out_packet(msc, data, len);

        case PHASE_NEED_RESET:
            usb_endpoint_set_halt(ep, true);
            return true;

        default:
            return false;                   /* the next CBW, early: hold it */
    }
}

static const usb_endpoint_handler_t in_handler = { .in_ready = in_ready };
static const usb_endpoint_handler_t out_handler = { .out_packet = out_packet };

static void reset_transport(usb_msc_t *msc) {
    msc->phase = PHASE_IDLE;
    msc->packet_used = 0;
    msc->done = 0;
    msc->length = 0;
    msc->host_length = 0;
    msc->flush_before_status = false;
    msc->eject_after_flush = false;
    msc->resume_needed = false;
}

/* Both endpoints or neither: a half-open pair is left closed, and the
 * function stays silent */
static void msc_configured(void *instance, bool configured) {
    usb_msc_t *msc = instance;

    msc->configured = false;
    reset_transport(msc);
    msc->in_ep = NULL;
    msc->out_ep = NULL;
    msc->prevent_removal = false;
    msc->detaching = false;
    msc->host_stopped = false;
    msc->reconnect_armed = false;

    if (!configured) {
        return;
    }

    msc->in_ep = usb_endpoint_open(msc->in_address, USB_TRANSFER_TYPE_BULK, BULK_PACKET_SIZE, &in_handler, msc);
    msc->out_ep = usb_endpoint_open(msc->out_address, USB_TRANSFER_TYPE_BULK, BULK_PACKET_SIZE, &out_handler, msc);

    if (msc->in_ep == NULL || msc->out_ep == NULL) {
        usb_endpoint_close(msc->in_ep);
        usb_endpoint_close(msc->out_ep);
        msc->in_ep = NULL;
        msc->out_ep = NULL;
        return;
    }

    msc->configured = true;
}

static uint16_t msc_build_descriptors(void *instance, uint8_t *buf, uint16_t max_len, uint8_t first_interface) {
    usb_msc_t *msc = instance;
    uint16_t needed = sizeof(usb_interface_descriptor_t) + 2 * sizeof(usb_endpoint_descriptor_t);
    uint16_t offset = 0;
    uint8_t number;

    if (max_len < needed) {
        return 0;
    }

    msc->interface = first_interface;
    number = usb_endpoint_allocate_number();
    msc->in_address = (uint8_t) (number | USB_ENDPOINT_DIRECTION_IN);
    msc->out_address = (uint8_t) (number | USB_ENDPOINT_DIRECTION_OUT);

    offset = (uint16_t) (offset + usb_descriptor_write_interface(buf + offset, msc->interface, 0, 2,
                                                                USB_CLASS_MASS_STORAGE, USB_MSC_SUBCLASS_SCSI,
                                                                USB_MSC_PROTOCOL_BOT,
                                                                usb_descriptor_add_string(msc->config.name)));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, msc->in_address,
                                                               USB_TRANSFER_TYPE_BULK, BULK_PACKET_SIZE, 0));
    offset = (uint16_t) (offset + usb_descriptor_write_endpoint(buf + offset, msc->out_address,
                                                               USB_TRANSFER_TYPE_BULK, BULK_PACKET_SIZE, 0));
    return offset;
}

/* ------------------------------------------------------------------------- */
/* Class requests                                                            */
/* ------------------------------------------------------------------------- */

/* Bulk-Only Mass Storage Reset: ready for a CBW. The halts stay for the
 * host to clear (BOT 3.1). */
static bool handle_reset(usb_msc_t *msc, const usb_setup_packet_t *setup) {
    if (setup->wValue != 0 || setup->wLength != 0 || (setup->bmRequestType & USB_ENDPOINT_DIRECTION_IN)) {
        return false;
    }

    reset_transport(msc);
    msc->stats.resets++;
    usb_control_ack();
    return true;
}

static bool handle_get_max_lun(const usb_setup_packet_t *setup) {
    static const uint8_t max_lun = 0;

    if (setup->wValue != 0 || setup->wLength != 1 || !(setup->bmRequestType & USB_ENDPOINT_DIRECTION_IN)) {
        return false;
    }

    usb_control_send(&max_lun, 1);
    return true;
}

static bool msc_control_request(void *instance, const usb_setup_packet_t *setup) {
    usb_msc_t *msc = instance;

    if (usb_setup_recipient(setup) != USB_REQUEST_RECIPIENT_INTERFACE || setup->wIndex != msc->interface
        || usb_setup_type(setup) != USB_REQUEST_TYPE_CLASS) {
        return false;
    }

    switch (setup->bRequest) {
        case USB_MSC_REQUEST_RESET:
            return handle_reset(msc, setup);

        case USB_MSC_REQUEST_GET_MAX_LUN:
            return handle_get_max_lun(setup);

        default:
            return false;
    }
}

/* ------------------------------------------------------------------------- */
/* Orderly disconnect                                                        */
/* ------------------------------------------------------------------------- */

static bool detach_pending(usb_msc_t *msc);
static void msc_suspended(void *instance, bool suspended);

/* From here on, commands that need the medium answer NOT READY */
static void msc_detach_begin(void *instance) {
    usb_msc_t *msc = instance;

    msc->detaching = true;
}

/* A command is between its CBW and the host collecting its CSW */
static bool command_in_progress(const usb_msc_t *msc) {
    return msc->phase != PHASE_IDLE && msc->phase != PHASE_NEED_RESET;
}

/* Thread context with the USB interrupt running, every millisecond until
 * false. The command in progress is let finish - its held packets and
 * write-backs need the service. The cache is written back on every call,
 * not only at the end: a host that stops half-way through a command leaves
 * this waiting until the timeout, and what earlier commands wrote must not
 * go with it. */
static bool msc_detach_pending(void *instance, uint32_t elapsed_ms) {
    (void) elapsed_ms;

    return detach_pending(instance);
}

static const usb_class_driver_t msc_class_driver = {
    .name = "MSC",
    .interface_count = 1,
    .build_descriptors = msc_build_descriptors,
    .configured = msc_configured,
    .control_request = msc_control_request,
    .detach_begin = msc_detach_begin,
    .detach_pending = msc_detach_pending,
    .suspended = msc_suspended,
};

/* ------------------------------------------------------------------------- */
/* Service: the medium's slow work, in the async context                     */
/* ------------------------------------------------------------------------- */

static bool idle_long_enough(const usb_msc_t *msc) {
    return usb_time_us() - msc->last_write_us >= PICO_USB_MSC_IDLE_FLUSH_MS * 1000u;
}

static void report_flush(usb_msc_t *msc, bool failed) {
    usb_endpoint_t *in = msc->in_ep;

    msc->flush_failed = failed;
    msc->flush_requested = false;
    usb_memory_barrier();
    msc->flush_done = true;

    if (in != NULL) {
        usb_endpoint_request_service(in);
    }
}

/* A command waits for everything to be written back. A write between the
 * request and now dirties the medium again; that is written back on the
 * next pass rather than reported done. */
static void serve_flush_request(usb_msc_t *msc) {
    bool ok;

    if (!msc->present) {
        report_flush(msc, false);
        return;
    }

    msc->stats.flushes++;
    ok = medium_write_back(msc);

    if (!ok) {
        msc->stats.flush_errors++;
        medium_write_lost(msc);             /* reported by this command instead */
        report_flush(msc, true);
    } else if (medium_clean(msc)) {
        report_flush(msc, false);
    }
}

/* Only an inserted medium is touched: once ejected, the application may
 * format it without the service getting in the way */
static void serve_medium(usb_msc_t *msc) {
    bool flush;

    if (!msc->present) {
        return;
    }

    flush = !medium_clean(msc) && idle_long_enough(msc);
    if (flush) {
        msc->stats.flushes++;
    }

    if (!msc->medium.ops->task(msc->medium.context, flush) && flush) {
        msc->stats.flush_errors++;
    }

    note_lost_write(msc);
}

static void resume_held_packet(usb_msc_t *msc) {
    usb_endpoint_t *out = msc->out_ep;

    if (!msc->resume_needed) {
        return;
    }

    msc->resume_needed = false;
    usb_memory_barrier();

    if (out != NULL) {
        usb_endpoint_out_resume(out);
    }
}

/* The idle write-back: due PICO_USB_MSC_IDLE_FLUSH_MS after the last
 * write, on the context's alarm, so it happens with the bus suspended too */
static void arm_idle_timer(usb_msc_t *msc) {
    uint32_t idle_ms = (usb_time_us() - msc->last_write_us) / 1000u;
    uint32_t due_ms = idle_ms < PICO_USB_MSC_IDLE_FLUSH_MS ? PICO_USB_MSC_IDLE_FLUSH_MS - idle_ms : 1;

    async_context_remove_at_time_worker(msc->context, &msc->idle_worker);

    if (msc->present && !medium_clean(msc)) {
        async_context_add_at_time_worker_in_ms(msc->context, &msc->idle_worker, due_ms);
    }
}

static void arm_reconnect_timer(usb_msc_t *msc);

static void service(usb_msc_t *msc) {
    if (msc->flush_requested) {
        serve_flush_request(msc);
    }

    serve_medium(msc);
    resume_held_packet(msc);
    arm_idle_timer(msc);
    arm_reconnect_timer(msc);
}

static void service_worker(async_context_t *context, async_when_pending_worker_t *worker) {
    (void) context;
    service(worker->user_data);
}

static void idle_worker(async_context_t *context, async_at_time_worker_t *worker) {
    (void) context;
    service(worker->user_data);
}

/* From the USB interrupt, on either core */
static void wake_service(usb_msc_t *msc) {
    async_context_set_work_pending(msc->context, &msc->service_worker);
}

/* ------------------------------------------------------------------------- */
/* Reconnect after a host power-off                                          */
/* ------------------------------------------------------------------------- */

/* The interrupt arms it; the timer is the worker's to set */
static void arm_reconnect_timer(usb_msc_t *msc) {
    if (!msc->reconnect_armed || msc->reconnect_disconnected) {
        return;
    }

    msc->reconnect_armed = false;
    async_context_remove_at_time_worker(msc->context, &msc->reconnect_worker);
    async_context_add_at_time_worker_in_ms(msc->context, &msc->reconnect_worker, PICO_USB_MSC_RECONNECT_MS);
}

/* A fresh enumeration should find the disk: undo the host's eject */
static void reinsert_after_host_eject(usb_msc_t *msc) {
    uint32_t state = usb_lock_enter();

    if (msc->ejected_by_host && msc->medium.ops != NULL) {
        msc->ejected_by_host = false;
        msc->present = true;
    }
    usb_lock_exit(state);
}

/* Two steps: off the bus once the suspend has lasted, on again after the
 * gap. A resume meanwhile means the host was only asleep. */
static void reconnect_worker(async_context_t *context, async_at_time_worker_t *worker) {
    usb_msc_t *msc = worker->user_data;

    if (msc->reconnect_disconnected) {
        msc->reconnect_disconnected = false;
        usb_device_connect();
        return;
    }

    if (!usb_device_is_suspended() || !usb_device_is_configured()) {
        return;
    }

    msc->stats.reconnects++;
    msc->reconnect_disconnected = true;
    usb_device_disconnect();
    reinsert_after_host_eject(msc);
    async_context_add_at_time_worker_in_ms(context, worker, PICO_USB_MSC_RECONNECT_GAP_MS);
}

/* USB interrupt: a suspend soon after a host stop is probably the port
 * being disabled */
static void msc_suspended(void *instance, bool suspended) {
    usb_msc_t *msc = instance;
    bool soon_after_stop = usb_time_us() - msc->host_stopped_us < PICO_USB_MSC_RECONNECT_ARM_MS * 1000u;

    if (PICO_USB_MSC_RECONNECT_MS == 0 || !suspended || !msc->host_stopped || !soon_after_stop) {
        return;
    }

    msc->host_stopped = false;
    msc->reconnect_armed = true;
    wake_service(msc);
}

/* ------------------------------------------------------------------------- */
/* Thread side: run in the context, serialised with the service             */
/* ------------------------------------------------------------------------- */

/* A lost write is the caller's to report, and the host's to hear of too:
 * it was told the data had been written */
static uint32_t write_back_in_context(void *param) {
    usb_msc_t *msc = param;
    bool written;

    if (msc->medium.ops == NULL) {
        return 1;
    }

    written = medium_write_back(msc) && medium_clean(msc);
    note_lost_write(msc);

    return written;
}

/* One step of an orderly disconnect: the service's work, a held packet
 * resumed, and a write-back */
static uint32_t detach_step_in_context(void *param) {
    usb_msc_t *msc = param;

    service(msc);

    if (msc->present && !medium_clean(msc)) {
        medium_write_back(msc);
        note_lost_write(msc);
    }

    return 0;
}

static bool detach_pending(usb_msc_t *msc) {
    async_context_execute_sync(msc->context, detach_step_in_context, msc);

    return command_in_progress(msc) || (msc->present && !medium_clean(msc));
}

bool usb_msc_sync(usb_msc_t *msc) {
    return async_context_execute_sync(msc->context, write_back_in_context, msc) != 0;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

static bool attach_context(usb_msc_t *msc) {
    msc->context = msc->config.context != NULL ? msc->config.context : usb_msc_default_context();
    if (msc->context == NULL) {
        return false;
    }

    msc->service_worker.do_work = service_worker;
    msc->service_worker.user_data = msc;
    msc->idle_worker.do_work = idle_worker;
    msc->idle_worker.user_data = msc;
    msc->reconnect_worker.do_work = reconnect_worker;
    msc->reconnect_worker.user_data = msc;

    return async_context_add_when_pending_worker(msc->context, &msc->service_worker);
}

bool usb_msc_init(usb_msc_t *msc, const usb_msc_config_t *config) {
    memset(msc, 0, sizeof(*msc));
    msc->config = *config;
    usb_lock_init();

    if (!attach_context(msc)) {
        return false;
    }

    return usb_class_register(&msc_class_driver, msc);
}

/* The interrupt, on either core, checks present before each call into the
 * medium, so it goes false before the medium is replaced and true only
 * once the new one is complete */
void usb_msc_insert(usb_msc_t *msc, const usb_msc_medium_t *medium) {
    uint32_t state = usb_lock_enter();

    msc->present = false;
    usb_memory_barrier();

    msc->medium = *medium;
    msc->ejected_by_host = false;
    msc->deferred_error = false;
    msc->unit_attention = usb_device_is_configured();
    usb_memory_barrier();
    msc->present = medium->ops != NULL && medium->block_count > 0;

    usb_lock_exit(state);
}

bool usb_msc_eject(usb_msc_t *msc) {
    uint32_t state = usb_lock_enter();
    bool written;

    msc->present = false;
    msc->ejected_by_host = false;
    usb_lock_exit(state);

    /* Removal is reported as no medium; UNIT ATTENTION is for insertion */
    written = usb_msc_sync(msc);
    msc->unit_attention = false;

    return written;
}

/* Refused from the next WRITE on; one already in progress finishes. The
 * host is told the medium changed, which makes it read the write-protect
 * bit again (MODE SENSE). */
bool usb_msc_set_read_only(usb_msc_t *msc, bool read_only) {
    uint32_t state = usb_lock_enter();
    bool changed = msc->medium.read_only != read_only;

    msc->medium.read_only = read_only;
    if (changed && msc->present) {
        msc->unit_attention = usb_device_is_configured();
    }
    usb_lock_exit(state);

    return usb_msc_sync(msc);
}

bool usb_msc_read_only(const usb_msc_t *msc) {
    return msc->medium.read_only;
}

bool usb_msc_present(const usb_msc_t *msc) {
    return msc->present;
}

bool usb_msc_ejected_by_host(const usb_msc_t *msc) {
    return msc->ejected_by_host;
}

const usb_msc_stats_t *usb_msc_get_stats(const usb_msc_t *msc) {
    return &msc->stats;
}
