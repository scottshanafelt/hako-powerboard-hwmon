/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HAKO_POWER_H
#define HAKO_POWER_H

#include <linux/types.h>

#define HAKO_POWER_NUM_CHAN	4

/*
 * Convert the four raw ADC values of a W: reply to microwatts, using the
 * calibration for the given hardware revision.
 */
void hako_power_from_raw(u8 hw_major, u8 hw_minor,
			 const long raw[HAKO_POWER_NUM_CHAN],
			 long uw[HAKO_POWER_NUM_CHAN]);

#endif
