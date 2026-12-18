/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The stack on lib_pico_usb's CDC-NCM driver.
 *
 *   usb_ncm_init(&net, NULL);
 *   ipv4_usb_ncm_init(&net, &ip_config);
 *   usb_device_init(&device_config);        // or usb_device_init_on_core1()
 *
 * Takes the NCM instance's callbacks. Needs the driver's frames_available
 * callback.
 */

#ifndef PICO_IPV4_USB_NCM_H
#define PICO_IPV4_USB_NCM_H

#include "usb_ncm.h"

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/* After usb_ncm_init(), before usb_device_init(). One NCM instance. */
bool ipv4_usb_ncm_init(usb_ncm_t *ncm, const ipv4_config_t *config);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_USB_NCM_H */
