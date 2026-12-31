/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_usb_ncm.h
 *  \defgroup pico_ipv4_usb_ncm pico_ipv4_usb_ncm
 *  \ingroup pico_ipv4
 *
 * \brief The stack on lib_pico_usb's CDC-NCM driver
 *
 * \code
 *   usb_ncm_init(&net, NULL);
 *   ipv4_usb_ncm_init(&net, &ip_config);
 *   usb_device_init(&device_config);        // or usb_device_init_on_core1()
 * \endcode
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

/*! \brief Start the stack with a CDC-NCM instance as its link
 *  \ingroup pico_ipv4_usb_ncm
 *
 * Call after usb_ncm_init(), before usb_device_init(). One NCM instance. Calls ipv4_init() and, if that
 * succeeds, replaces the instance's callbacks with the stack's.
 *
 * \param ncm The NCM instance, initialised
 * \param config As for ipv4_init()
 * \return false if ipv4_init() failed
 */
bool ipv4_usb_ncm_init(usb_ncm_t *ncm, const ipv4_config_t *config);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_USB_NCM_H */
