/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file usb_multicore.h
 *  \defgroup pico_usb_multicore pico_usb_multicore
 *  \ingroup pico_usb
 *
 * \brief Run all USB interrupts on core 1 (link pico_usb_multicore)
 *
 * The USB interrupt always runs on the core that calls usb_device_init().
 * If core 1 has other work to do, call usb_device_init() yourself at the
 * start of your core 1 function. If core 1 is free, this helper does it:
 * it launches core 1, which initialises the device and then sleeps between
 * USB interrupts.
 */

#ifndef PICO_USB_MULTICORE_H
#define PICO_USB_MULTICORE_H

#include "usb_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! \brief Initialise the device on core 1, which then services every USB interrupt
 *  \ingroup pico_usb_multicore
 *
 * Call from core 0, after the class instances have been initialised and
 * in place of usb_device_init(). Launches core 1 with
 * multicore_launch_core1(), so core 1 must not be in use already. Returns
 * once the device is initialised.
 *
 * \param config As for usb_device_init(); must stay valid until this returns
 */
void usb_device_init_on_core1(const usb_device_config_t *config);

#ifdef __cplusplus
}
#endif

#endif /* PICO_USB_MULTICORE_H */
