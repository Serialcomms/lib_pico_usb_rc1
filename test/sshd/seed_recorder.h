/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Seeds for the fuzz targets (test/fuzz), taken from the host tests: with
 * FUZZ_SEED_DIR set in the environment, the frames each test puts on the
 * wire and the time it lets pass are written there in the form
 * test/fuzz/fuzz_frames.c reads. Without it, nothing is done.
 */

#ifndef SEED_RECORDER_H
#define SEED_RECORDER_H

#include <stdint.h>

/* The fakes were reset: what follows is another test */
void seed_recorder_new_test(void);

void seed_recorder_frame(const uint8_t *frame, uint16_t len);
void seed_recorder_advance_ms(uint32_t ms);

#endif /* SEED_RECORDER_H */
