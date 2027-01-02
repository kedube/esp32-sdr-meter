/* SPDX-License-Identifier: Apache-2.0
 *
 * The chips of an RTL-SDR: an RTL2832U, which digitizes and has the USB port, and the tuner
 * behind it. Made for the RTL-SDR Blog V3 and V4L; others with an R820T, R820T2, R860 or
 * R828D tuner, such as the V4, work the same way.
 * No ESP-IDF here, so that it can be tested on a PC. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

/** Pairs of I and Q per second, and also how much it hears at once, in Hz. */
#define RTLSDR_RATE 2400000u
#define RTLSDR_GAIN_MAX 21

bool rtlsdr_known(uint16_t vendor, uint16_t product);

/**
 * Sets everything up but the frequency and the gain. Returns false if a chip does not answer.
 *
 * @param maker, model  The texts stored in the RTL-SDR. Only these tell a V4L from a V3.
 * @param tuner         Gets the kind of tuner, or NULL if it is one that is not supported
 */
bool rtlsdr_init(const char *maker, const char *model, const char **tuner);

/** Works while receiving, too. `gain` goes from 0 to RTLSDR_GAIN_MAX. */
bool rtlsdr_tune(uint32_t freq_hz, unsigned gain, bool bias_tee);

/** Whether the tuner says that it has settled on the frequency. */
bool rtlsdr_locked(void);

/** The samples start now, on the bulk endpoint. */
bool rtlsdr_start(void);
/** No more samples, and the tuner goes to sleep. rtlsdr_init() wakes it up. */
void rtlsdr_stop(void);

/* ------------------------------------------------- for whoever uses this */

/** A vendor request with number 0. Returns the bytes transferred, or -1. */
int rtlsdr_control(bool in, uint16_t value, uint16_t index, void *data, uint16_t len);
void rtlsdr_wait(uint32_t ms);
