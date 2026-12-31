/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_msc.h
 *  \defgroup pico_usb_msc pico_usb_msc
 *  \ingroup pico_usb
 *
 * \brief Mass storage class driver: one logical unit over Bulk-Only Transport with the SCSI transparent command set
 *
 * The combination every host drives with its built-in USB disk driver.
 *
 * The driver moves 512-byte blocks between the host and a medium, a table
 * of callbacks supplied by the application or by a ready-made one such as
 * the onboard flash disk (usb_msc_flash.h). Packets are handled in the
 * USB interrupt; anything slow - a flash erase, say - is done by a worker
 * in an async context (pico/async_context.h) while the host is NAKed.
 *
 * By default the driver creates a threadsafe-background context on the
 * core that calls usb_msc_init(): the worker runs in a low-priority
 * interrupt there, and the application calls nothing. An application with
 * a context of its own passes it in config.context instead; a poll context
 * then needs async_context_poll() in the main loop, as usual.
 */

#ifndef PICO_USB_MSC_H
#define PICO_USB_MSC_H

#include <stdint.h>
#include <stdbool.h>

#include "pico/async_context.h"

#include "usb_config.h"
#include "usb_endpoint.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USB_MSC_BLOCK_SIZE  512u    /*!< Bytes in a block */

/*! \brief What a medium's write() returns
 *  \ingroup pico_usb_msc
 */
typedef enum {
    USB_MSC_IO_DONE = 0,        /*!< Data taken */
    USB_MSC_IO_BUSY,            /*!< Offered again once task() has run */
    USB_MSC_IO_ERROR,           /*!< Write failed */
} usb_msc_io_t;

/*! \brief A medium's functions
 *  \ingroup pico_usb_msc
 *
 * read() and write() run in the USB interrupt and must not
 * block; each moves part of one block, at most one packet (64 bytes), at
 * offset bytes into block lba. Each function is passed the context of
 * usb_msc_medium_t.
 */
typedef struct {
    /*! Fill buf. Return false for an unrecoverable read error. */
    bool (*read)(void *context, uint32_t lba, uint16_t offset, uint8_t *buf, uint16_t len);

    /*! Take data. USB_MSC_IO_BUSY holds the packet (the host is NAKed) until
     * task() has run; it is offered again, whole, afterwards. */
    usb_msc_io_t (*write)(void *context, uint32_t lba, uint16_t offset, const uint8_t *data, uint16_t len);

    /*! In the async context's worker (a low-priority interrupt with the
     * default context): do what write() was waiting for, and with flush
     * set write back everything held. Return false if writing back
     * failed. */
    bool (*task)(void *context, bool flush);

    /*! Any context: true when nothing is waiting to be written back. NULL for a
     * write-through medium. */
    bool (*clean)(void *context);

    /*! In the worker, after task(): true, once, if data the host was told
     * had been written has since been lost - a write-back that failed and
     * was given up. The host is told on its next command (MEDIUM ERROR,
     * WRITE ERROR) unless a command waiting for the write-back already
     * failed for it. NULL if writes are never lost that way. */
    bool (*write_lost)(void *context);
} usb_msc_medium_ops_t;

/*! \brief A medium, as given to usb_msc_insert()
 *  \ingroup pico_usb_msc
 */
typedef struct {
    const usb_msc_medium_ops_t *ops;
    void *context;                  /*!< Passed to each of ops */
    uint32_t block_count;           /*!< 512-byte blocks */
    bool read_only;
} usb_msc_medium_t;

/*! \brief What usb_msc_init() is given
 *  \ingroup pico_usb_msc
 */
typedef struct {
    const char *name;               /*!< Interface string; may be NULL */
    const char *vendor;             /*!< INQUIRY, at most 8 characters */
    const char *product;            /*!< INQUIRY, at most 16 characters */
    const char *revision;           /*!< INQUIRY, at most 4 characters */
    const char *serial;             /*!< Unit serial number VPD page; may be NULL */
    bool fixed;                     /*!< Report a fixed disk, not removable media */
    async_context_t *context;       /*!< For the medium's work; NULL: the driver's own */
} usb_msc_config_t;

/*! \brief Counters since usb_msc_init(), read with usb_msc_get_stats()
 *  \ingroup pico_usb_msc
 */
typedef struct {
    uint32_t commands;
    uint32_t blocks_read;
    uint32_t blocks_written;
    uint32_t failed;                /*!< Commands answered CHECK CONDITION */
    uint32_t phase_errors;
    uint32_t invalid_cbws;          /*!< Each needs a reset from the host */
    uint32_t resets;                /*!< Bulk-Only Mass Storage Reset */
    uint32_t flushes;               /*!< Write-backs asked of the medium */
    uint32_t flush_errors;
    uint32_t deferred_errors;       /*!< Lost writes reported on a later command */
    uint32_t reconnects;            /*!< After a host power-off; see PICO_USB_MSC_RECONNECT_MS */
} usb_msc_stats_t;

/*! \brief One mass storage function
 *  \ingroup pico_usb_msc
 *
 * Private: do not access the members directly.
 */
typedef struct usb_msc usb_msc_t;

/* Private: do not access the members directly */
struct usb_msc {
    usb_msc_config_t config;
    usb_msc_medium_t medium;
    volatile bool present;              /* a medium is inserted */

    uint8_t interface;
    uint8_t in_address;
    uint8_t out_address;
    usb_endpoint_t *volatile in_ep;     /* set / cleared by the interrupt */
    usb_endpoint_t *volatile out_ep;
    volatile bool configured;           /* both endpoints open */

    /* Command in progress: interrupt only */
    volatile uint8_t phase;             /* read by the thread during a disconnect */
    uint32_t tag;
    uint32_t host_length;               /* dCBWDataTransferLength */
    uint32_t done;                      /* data bytes moved so far */
    uint32_t length;                    /* data bytes the device moves */
    bool host_in;
    bool from_medium;                   /* READ / WRITE: data is blocks */
    bool flush_before_status;           /* SYNCHRONIZE CACHE, FUA, eject */
    bool eject_after_flush;
    uint8_t status;                     /* CSW bStatus */
    uint32_t lba;
    uint16_t packet_used;               /* bytes of a held OUT packet already taken */
    uint8_t response[64];

    /* Sense data for REQUEST SENSE */
    uint8_t sense_key;
    uint8_t sense_code;
    uint8_t sense_qualifier;
    bool unit_attention;
    bool prevent_removal;
    volatile bool deferred_error;       /* a lost write to report; set by the worker */

    /* Interrupt -> thread */
    volatile bool resume_needed;        /* an OUT packet waits for task() */
    volatile bool flush_requested;
    volatile bool flush_done;
    volatile bool flush_failed;
    volatile uint32_t last_write_us;
    volatile bool ejected_by_host;
    volatile bool detaching;            /* orderly disconnect under way */

    async_context_t *context;
    async_when_pending_worker_t service_worker;
    async_at_time_worker_t idle_worker;

    /* Reconnect after a host power-off */
    volatile bool host_stopped;         /* START STOP UNIT stop or eject seen */
    volatile uint32_t host_stopped_us;
    volatile bool reconnect_armed;      /* suspended soon after: the worker decides */
    bool reconnect_disconnected;        /* off the bus, connecting again next */
    async_at_time_worker_t reconnect_worker;

    usb_msc_stats_t stats;
};

/*! \brief Initialise the function and register it with the device core
 *  \ingroup pico_usb_msc
 *
 * Call before usb_device_init(), in thread context. Starts with no medium.
 *
 * \param msc The function; cleared here
 * \param config Copied; must not be NULL
 * \return false if there is no async context to be had (the default one needs a free user IRQ) or
 *         PICO_USB_MAX_CLASS_INSTANCES is exceeded
 */
bool usb_msc_init(usb_msc_t *msc, const usb_msc_config_t *config);

/*! \brief The threadsafe-background context the driver creates when none is given
 *  \ingroup pico_usb_msc
 *
 * Created on the core that first asks. Other code may put its own workers
 * on it.
 *
 * \return The context, or NULL if it cannot be created
 */
async_context_t *usb_msc_default_context(void);

/*! \brief Insert a medium
 *  \ingroup pico_usb_msc
 *
 * Before or after usb_device_init(). After enumeration the host is told the
 * medium changed (UNIT ATTENTION). Thread context.
 *
 * \param msc The function
 * \param medium Copied
 */
void usb_msc_insert(usb_msc_t *msc, const usb_msc_medium_t *medium);

/*! \brief Write back and remove the medium
 *  \ingroup pico_usb_msc
 *
 * The host sees no medium. Thread context; the host should have unmounted
 * it first.
 *
 * \param msc The function
 * \return false if writing back failed
 */
bool usb_msc_eject(usb_msc_t *msc);

/*! \brief Whether a medium is inserted
 *  \ingroup pico_usb_msc
 *
 * \param msc The function
 * \return true while a medium is inserted
 */
bool usb_msc_present(const usb_msc_t *msc);

/*! \brief Write-protect the medium, or allow writes again
 *  \ingroup pico_usb_msc
 *
 * The host sees the write-protect bit and WRITE fails with DATA PROTECT.
 * The host is told the medium changed so that it notices; unmount it on the
 * host first, as a file system mounted for writing does not expect writes
 * to start failing. Writes back what is held. Thread context.
 *
 * \param msc The function
 * \param read_only true to write-protect, false to allow writes
 * \return false if writing back failed
 */
bool usb_msc_set_read_only(usb_msc_t *msc, bool read_only);

/*! \brief Whether the medium is write-protected
 *  \ingroup pico_usb_msc
 *
 * \param msc The function
 * \return true if the medium is read-only
 */
bool usb_msc_read_only(const usb_msc_t *msc);

/*! \brief Whether the host ejected the medium (START STOP UNIT)
 *  \ingroup pico_usb_msc
 *
 * It stays out until usb_msc_insert() or the host loads it again.
 *
 * \param msc The function
 * \return true while the medium is out because the host ejected it
 */
bool usb_msc_ejected_by_host(const usb_msc_t *msc);

/*! \brief Write back everything now, before a reboot or power-down
 *  \ingroup pico_usb_msc
 *
 * Thread context, on either core; not from a worker of the driver's context.
 *
 * usb_device_reboot() and usb_device_orderly_disconnect() do this as part
 * of the orderly disconnect when called from thread context while
 * configured, as does a reboot the host asks for (the CDC 1200 baud
 * request): commands that need the medium answer NOT READY from then on,
 * the one in progress is let finish, and the cache is written back, all
 * within PICO_USB_DETACH_TIMEOUT_MS. Not configured (no host, or
 * suspended), there is no orderly disconnect: call this first.
 *
 * \param msc The function
 * \return false if writing back failed
 */
bool usb_msc_sync(usb_msc_t *msc);

/*! \brief The function's counters
 *  \ingroup pico_usb_msc
 *
 * \param msc The function
 * \return Counters since usb_msc_init(); never NULL
 */
const usb_msc_stats_t *usb_msc_get_stats(const usb_msc_t *msc);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_MSC_H */
